#pragma once
/// @file
/// One immutable geometry/resource decision shared by document and selection drawing.

#include <memory>
#include <optional>
#include <vector>

#include "donner/editor/CapturedPresentation.h"
#include "donner/editor/GlTextureCache.h"
#include "donner/editor/SelectTool.h"
#include "donner/editor/ViewportState.h"

namespace donner::editor {

/// Resolve one camera mapping shared by pixel and chrome placement.
/// @param viewport Camera and logical pane geometry.
/// @param framebufferFromLogicalScale Physical pixels per logical pixel, independently per axis.
Transform2d PresentedFramebufferFromDocumentTransform(const ViewportState& viewport,
                                                      const Vector2d& framebufferFromLogicalScale);

/// Intersect the artboard with the pane, refusing invalid or empty rectangles.
/// @param paneRect Logical pane clip.
/// @param imageRect Artboard extent in the same coordinate space.
/// @return Clip rectangle for presented document pixels, or empty when a corner is not finite or
///   the rectangles do not overlap.
[[nodiscard]] std::optional<Box2d> PresentedImageClipRect(const Box2d& paneRect,
                                                          const Box2d& imageRect);

/// Transient UI adornments, distinct from selection geometry captured with the document pixels.
struct PresentationDecorations {
  std::optional<Box2d> marqueeDoc;  //!< Marquee rectangle in document space, while dragging one.
  std::vector<Entity> sourceHover;  //!< Elements highlighted by source-pane hover.
  Entity lockedFlashEntity = entt::null;          //!< Locked element flashing a rejected selection.
  float lockedFlashIntensity = 0.0f;              //!< Fade intensity of the locked-element flash.
  std::optional<Path> penPreviewSegmentDoc;       //!< Pen segment that a click would commit.
  std::optional<Vector2d> penCloseAffordanceDoc;  //!< First anchor highlighted to close the path.

  /// Text-editing caret, frame and selection for an open text session.
  std::optional<CapturedPresentation::TextEditing> textEditing;
  /// Annotations of the open session, one per measured document revision, oldest first. A raster
  /// whose capture carries none uses the one measured at its captured revision.
  std::vector<CapturedPresentation::TextEditing> measuredTextEditing;
  /// Text-box creation preview while the text tool drags one out.
  std::optional<SelectionChromeSnapshot::TextBoxDragPreview> textBoxDragPreviewDoc;
};

class FramePresentation;

/// The missing proof that prevented an otherwise coherent frame from being installed.
enum class FramePresentationFailure {
  None,
  MissingResources,
  InvalidInput,
  MissingOverview,
  IncompatiblePose,
  InsufficientCoverage,
  MissingSelectionGeometry,
  UploadRefused,
  MissingTextEditingGeometry
};

/// A sealed frame, when available, and the exact work needed to complete its presentation.
struct FramePresentationBuildResult {
  std::shared_ptr<const FramePresentation> frame;  //!< Sealed frame, or null when none was built.

  /// Missing proof that kept the frame from being built or complete; `None` when it is complete.
  FramePresentationFailure failure = FramePresentationFailure::None;
};

/// Pointer/button state consumed while sealing one immutable presented frame.
struct PresentationInputIdentity {
  Vector2d pointerPosition;  //!< Logical screen position whose intent the frame represents.
  bool mouseDown = false;    //!< Whether the primary button was held for that intent.
};

/// Input intent consumed once while sealing a frame; draw callbacks cannot consult it later.
struct FramePresentationInput {
  std::uint64_t frameId = 0;                //!< Nonzero identity of the UI frame being sealed.
  PresentationInputIdentity inputIdentity;  //!< Pointer/button state sealed with the frame.
  /// Same-gesture input represented by retained resource pixels before live pointer projection.
  std::optional<PresentationInputIdentity> representedResourceInputIdentity;
  ViewportState viewport;                 //!< Camera and pane geometry for this frame.
  Box2d paneClipRect;                     //!< Render-pane clip rectangle in logical pixels.
  std::vector<Entity> selection;          //!< Selected objects, in selection order.
  PresentationIdentity documentIdentity;  //!< Live document scene the frame should present.
  bool pendingDocumentMutations = false;  //!< Input not yet incorporated into a guarded capture.

  /// Drag poses the pointer requests, including a released drag that is still settling.
  std::optional<SelectTool::ActiveDragPreview> desired;
  SelectionChromeDetail detail = SelectionChromeDetail::Full;  //!< Selection chrome detail level.
  PresentationDecorations decorations;        //!< Transient UI adornments drawn with this frame.
  Entity suppressedLayerEntity = entt::null;  //!< Layer whose tiles are hidden; null hides none.
  bool suppressSelectionPixels = false;       //!< Hide tiles owned by selected objects.
  bool includeChrome = true;                  //!< Whether the frame draws editor chrome.

  /// Complete vector paint and geometry replacing one independently owned raster layer.
  std::shared_ptr<const CapturedPresentation> livePathReplacement;
  /// Latest owning element-space pen geometry, paired with the replacement capture identity.
  std::shared_ptr<const Path> penPathGeometryLocal;
};

/// Immutable, validated pixel/geometry binding used by every draw pass for a presented frame.
class FramePresentation {
public:
  /**
   * Resolve presentation from a complete resource manifest, without reading a live document.
   * @param resources Atomically published textures and matching captured scene.
   * @param input This UI frame's pointer, selection and camera intent.
   * @param selectionCapture Optional new selection captured from exactly the same scene revision.
   * @param previous Prior frame, used to retain text adornments while newer text is rendering.
   * @return A sealed frame, or null when the resource/geometry binding is invalid.
   */
  [[nodiscard]] static FramePresentationBuildResult Build(
      std::shared_ptr<const GlTextureCache::PresentationResources> resources,
      const FramePresentationInput& input,
      std::shared_ptr<const CapturedPresentation> selectionCapture = nullptr,
      std::shared_ptr<const FramePresentation> previous = nullptr);

  /// Select the exact raster source against which selection geometry may be recaptured.
  /// @param resources Complete active/overview resource manifest.
  /// @param input Camera intent used by Build for the same frame.
  /// @param previous Prior frame passed to Build, whose moved objects can require the overview.
  /// @return Selected immutable capture, or null if no complete source covers this camera.
  [[nodiscard]] static std::shared_ptr<const CapturedPresentation> CaptureForFrame(
      const std::shared_ptr<const GlTextureCache::PresentationResources>& resources,
      const FramePresentationInput& input, const FramePresentation* previous = nullptr);

  /// Whether active raster coverage contains every visible artboard point in this pane.
  /// @param coverage Active raster extent and whether it is viewport-bounded.
  /// @param viewport Camera mapping for the prospective frame.
  /// @param paneClipRect Logical screen-space clip for that pane.
  [[nodiscard]] static bool ActiveRasterCoversPane(const PresentationCoverageDiagnostics& coverage,
                                                   const ViewportState& viewport,
                                                   const Box2d& paneClipRect);

  /// Check whether a candidate can preserve every affine pose already visible to the user.
  /// @param capture Candidate geometry and pose provenance.
  /// @param tiles Candidate renderer-owned tile identities.
  /// @param previous Last installed frame, or null before first presentation.
  /// @param latestCommittedScene True when @p capture is the current committed scene with no
  ///   pending mutations; such a capture need not preserve poses @p previous still holds.
  [[nodiscard]] static bool CanAdopt(const CapturedPresentation& capture,
                                     std::span<const RenderResult::CompositedTile> tiles,
                                     const FramePresentation* previous,
                                     bool latestCommittedScene = false);
  /// Objects still shown at a pose that has not been incorporated into their raster capture.
  [[nodiscard]] const std::vector<PresentationPose>& overrides() const UTILS_LIFETIME_BOUND {
    return overrides_;
  }
  /// Solid vector paint replacing the raster layer at its original paint-order position.
  [[nodiscard]] const std::optional<SelectionChromeSnapshot>& replacementPaint() const
      UTILS_LIFETIME_BOUND {
    return replacementPaint_;
  }
  /// Frame identity shared by both GPU passes and any diagnostic capture.
  [[nodiscard]] std::uint64_t frameId() const { return frameId_; }
  /// Pointer/button state sealed with this frame's pixels and poses.
  [[nodiscard]] const PresentationInputIdentity& inputIdentity() const UTILS_LIFETIME_BOUND {
    return inputIdentity_;
  }
  /// Whether the frame shows only the retained overview raster family. False when the overview just
  /// fills in beside the active tiles; see \ref overviewTiles.
  [[nodiscard]] bool usesOverviewRaster() const { return useOverview_; }
  /// Author-space coverage of the raster family chosen for this immutable frame.
  [[nodiscard]] Box2d rasterDocumentRect() const {
    return useOverview_ ? resources_->coverage().overviewRasterDocumentRect
                        : resources_->coverage().activeRasterDocumentRect;
  }
  /// Pixel dimensions of the raster family chosen for this immutable frame.
  [[nodiscard]] Vector2i rasterOutputSizePx() const {
    return useOverview_ ? resources_->coverage().overviewOutputSizePx
                        : resources_->coverage().activeOutputSizePx;
  }
  /// Geometry source for selected objects, including a complete live vector replacement.
  [[nodiscard]] PresentationIdentity selectionIdentity() const {
    return livePathCapture_ != nullptr ? livePathCapture_->identity()
                                       : selectionCapture_->identity();
  }
  /// Raster/geometry provenance of this frame.
  [[nodiscard]] const PresentationIdentity& identity() const UTILS_LIFETIME_BOUND {
    return identity_;
  }
  /// One camera used by both document and chrome.
  [[nodiscard]] const ViewportState& viewport() const UTILS_LIFETIME_BOUND { return viewport_; }
  /// Clip region shared by the document and editor chrome.
  [[nodiscard]] const Box2d& paneClipRect() const UTILS_LIFETIME_BOUND { return paneClipRect_; }
  /// Visible artboard portion, captured with the camera.
  [[nodiscard]] const std::optional<Box2d>& documentClipRect() const UTILS_LIFETIME_BOUND {
    return documentClipRect_;
  }
  /// Apply the target framebuffer scale to this frame's one document camera.
  /// @param framebufferFromLogicalScale Physical pixels per logical pixel on the target.
  [[nodiscard]] Transform2d framebufferFromDocument(
      const Vector2d& framebufferFromLogicalScale) const {
    return screenFromDocument_ * Transform2d::Scale(framebufferFromLogicalScale);
  }
  /// Whether this frame includes editor chrome, rather than a content-only capture.
  [[nodiscard]] bool chromeEnabled() const { return chromeEnabled_; }
  /// Active raster geometry already resolved to the chosen absolute poses.
  [[nodiscard]] const std::vector<GlTextureCache::TileView>& tiles() const UTILS_LIFETIME_BOUND {
    return tiles_;
  }
  /// Overview tiles that fill the part of the pane outside \ref rasterDocumentRect. Empty when the
  /// active tiles cover the pane, and when \ref tiles holds the overview itself. They show the same
  /// scene as the active tiles, so they never supply a different selected-object pose.
  [[nodiscard]] const std::vector<GlTextureCache::TileView>& overviewTiles() const
      UTILS_LIFETIME_BOUND {
    return overviewTiles_;
  }
  /// Selection geometry resolved from the same capture and mapping as the tiles.
  [[nodiscard]] const SelectionChromeSnapshot& chrome() const UTILS_LIFETIME_BOUND {
    return chrome_;
  }
  /// Unculled selected bounds for hit testing and handles, including content-only captures.
  [[nodiscard]] const std::vector<Box2d>& selectionBounds() const UTILS_LIFETIME_BOUND {
    return selectionBounds_;
  }
  /// Whether selection geometry belongs to this frame's selected object set.
  [[nodiscard]] bool hasSelectionGeometry() const { return hasSelectionGeometry_; }
  /**
   * Whether this entire frame can remain visible while an editing capture lacks annotations.
   * @param input Current editing session and camera.
   * @param capture New raster whose text annotations are incomplete.
   * @return True only for the same editing subject, document, resources, canvas and camera.
   */
  [[nodiscard]] bool canRetainTextEditingFrame(const FramePresentationInput& input,
                                               const CapturedPresentation& capture) const;
  /// Whether the frame applied pointer intent to independently movable captured pixels.
  [[nodiscard]] bool followsPointer() const { return followsPointer_; }
  /// Chosen absolute object poses, also used to derive selection geometry.
  [[nodiscard]] const std::vector<PresentationPose>& poses() const UTILS_LIFETIME_BOUND {
    return poses_;
  }

  /// Resolve a screen point against the immutable geometry paired with this frame's raster.
  /// @param point Screen position in logical pixels.
  std::optional<svg::SVGGraphicsElement> pointerTargetAt(const Vector2d& point) const {
    const auto snapshot = rasterCapture_ ? rasterCapture_->pointerTargets() : nullptr;
    return snapshot ? snapshot->findIntersecting(viewport_.screenToDocument(point)) : std::nullopt;
  }

  /// Resolve a screen point for preview dispatch, including instantiated descendants.
  std::optional<svg::DonnerController::PointerTarget> pointerEventTargetAt(
      const Vector2d& point) const {
    const auto snapshot = rasterCapture_ ? rasterCapture_->pointerTargets() : nullptr;
    return snapshot ? snapshot->pointerTargetAt(viewport_.screenToDocument(point)) : std::nullopt;
  }

private:
  FramePresentation() = default;
  void initialize(const FramePresentationInput& input, bool useOverview, bool overviewBeside);
  bool retainDisplayedPoses(const FramePresentation* previous);
  bool chosenPosesHaveCoverage(const FramePresentationInput& input) const;
  void applyPointerIntent(const FramePresentationInput& input);
  void resolveInputIdentity(const FramePresentationInput& input);
  void projectSelectionGeometry();
  void resolveSelectionBounds(const FramePresentationInput& input);
  void resolveTiles(const FramePresentationInput& input);
  bool finishChrome(const FramePresentationInput& input, const FramePresentation* previous);
  bool canUseLivePathReplacement(const FramePresentationInput& input) const;
  std::optional<SelectionChromeSnapshot> livePathReplacementChrome(
      const FramePresentationInput& input) const;
  void applyLivePathReplacement(const FramePresentationInput& input);
  bool textMatchesFrame(const CapturedPresentation::TextEditing& text,
                        std::span<const Entity> selection) const;
  bool textMeasuresFrameDocument(const CapturedPresentation::TextEditing& text,
                                 std::span<const Entity> selection) const;
  bool sameTextEditingSession(const FramePresentationInput& input) const;
  bool applyMeasuredTextDecorations(const FramePresentationInput& input);
  bool applyDecorations(const FramePresentationInput& input, const FramePresentation* previous);
  void applyDetail(SelectionChromeDetail detail);
  std::optional<SelectionChromeSnapshot> liveAdornment(
      const CapturedPresentation::Adornment& item) const;
  SelectionChromeSnapshot projectAdornment(const CapturedPresentation::Adornment& item) const;
  void applyCapturedAdornments(const FramePresentationInput& input);
  std::shared_ptr<const GlTextureCache::PresentationResources> resources_;
  std::shared_ptr<const CapturedPresentation> selectionCapture_;
  std::shared_ptr<const CapturedPresentation> rasterCapture_;
  std::uint64_t frameId_ = 0;
  PresentationInputIdentity inputIdentity_;
  PresentationIdentity identity_;
  ViewportState viewport_;
  Box2d paneClipRect_;
  std::optional<Box2d> documentClipRect_;
  Transform2d screenFromDocument_;
  bool chromeEnabled_ = true;
  bool useOverview_ = false;
  std::vector<GlTextureCache::TileView> tiles_;
  std::vector<GlTextureCache::TileView> overviewTiles_;
  std::vector<PresentationPose> poses_;
  std::vector<PresentationPose> overrides_;
  SelectionChromeSnapshot chrome_;
  std::vector<Box2d> selectionBounds_;
  std::optional<SelectionChromeSnapshot> replacementPaint_;
  std::shared_ptr<const CapturedPresentation> livePathCapture_;
  std::optional<Entity>
      textEditingSubject_;  //!< Subject with a matched text annotation, even blank.
  bool hasSelectionGeometry_ = false;
  bool followsPointer_ = false;
};

}  // namespace donner::editor
