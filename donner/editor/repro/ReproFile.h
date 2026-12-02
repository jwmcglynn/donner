#pragma once
/// @file
///
/// Data model for a `.donner-repro` file: a recorded sequence of editor
/// UI inputs (mouse events, keyboard events, wheel events, window
/// resizes) plus enough session metadata to re-instantiate the editor
/// and replay the events deterministically.
///
/// The file records at the raw ImGui-input level (below menu action
/// dispatch, below tool dispatch, below the compositor) so every stage
/// of the stack - from Donner's DOM mutations down through the
/// RendererTinySkia pixel ops - is exercised during playback. That
/// breadth is the point: a recording made in the live editor
/// reproduces the bug regardless of which layer it lives in.
///
/// Format is one JSON object per line (NDJSON):
///
/// ```
/// {"v":3,"svg":"path.svg","svg_base":"path.svg","svg_hash":"fnv1a64:...",
///  "svg_src":"<svg>...</svg>","wnd":[1600,900],"scale":2.0,"exp":false}
/// {"f":0,"t":0.0,"dt":16.6,"mx":100.5,"my":50.2,"btn":0,"mod":0,
///  "mdx":12.4,"mdy":33.1,
///  "vp":{"ox":560,"oy":22,"pw":1040,"ph":878,"dpr":2,
///        "z":1.0,"pdx":446,"pdy":256,"psx":1080,"psy":461,
///        "vbx":0,"vby":0,"vbw":892,"vbh":512}}
/// {"f":1,"t":16.6,"dt":16.7,"mx":120.0,"my":50.0,"btn":1,"mod":0,
///  "e":[{"k":"mdown","b":0,"hit":{"id":"lightning","tag":"g"}}]}
/// ...
/// ```
///
/// Frame records carry the full mouse state plus any discrete events
/// that fired during that frame. Discrete events are keyed by short
/// type codes:
///
/// | code   | meaning                  | fields                        |
/// |--------|--------------------------|-------------------------------|
/// | mdown  | mouse button down        | b (button index 0-4), hit{}   |
/// | mup    | mouse button up          | b                             |
/// | kdown  | keyboard key down        | k (ImGui key enum), m (mods)  |
/// | kup    | keyboard key up          | k, m                          |
/// | chr    | character input          | c (UTF-32 code point)         |
/// | wheel  | mouse wheel              | dx, dy (float units)          |
/// | resize | window resize            | w, h                          |
/// | focus  | window focus change      | on (0/1)                      |
///
/// The "frame record" itself captures the continuous state (mouse
/// position + current button mask) so a dropped event in the discrete
/// list can't leave the player in an inconsistent state - the next
/// frame's state trumps.
///
/// Since v2 the frame record can also carry:
///   - `mdx` / `mdy`: mouse position in SVG-document coordinates
///   - `vp`: a snapshot of the editor viewport at record time
///   - `mdown.hit`: the element under the cursor at mouse-down time
///
/// Since v3 the metadata line can also carry a deterministic snapshot
/// of the initial SVG source:
///   - `svg_base`: basename of the originally opened filename
///   - `svg_hash`: stable content hash of `svg_src`
///   - `svg_src`: optional embedded SVG source text
///
/// Since v4 frame records can also carry semantic editor actions:
///   - `a`: ordered action objects for tool/paint operations that are not raw
///     pointer input.
///
/// Since v5 a document larger than the canvas opens fitted to it, as in the
/// live editor. Earlier recordings replay with the document at 100%, the
/// view their screen coordinates were recorded against.

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace donner::editor::repro {

/// File format version written by the current serializer.
///
/// The reader accepts:
/// - v1: legacy files with window-space mouse data only
/// - v2: adds doc-space mouse coords, viewport snapshots, and
///   mouse-down hit-test checkpoints
/// - v3: adds optional embedded SVG source snapshots
/// - v4: adds semantic frame actions (`a`)
/// - v5: documents larger than the canvas open fitted to it
constexpr int kReproFileVersion = 5;

/// First file version recorded with large documents opening fitted to the canvas.
constexpr int kFirstReproVersionWithFittedOpen = 5;

/// Maximum accepted `.donner-repro` file size.
constexpr size_t kMaximumReproFileSize = 64 * 1024 * 1024;

/// Maximum accepted metadata-line size, including an embedded SVG snapshot.
constexpr size_t kMaximumReproMetadataLineBytes = 32 * 1024 * 1024;

/// Maximum accepted frame-line size.
constexpr size_t kMaximumReproFrameLineBytes = 2 * 1024 * 1024;

/// Maximum decoded bytes accepted for one semantic action property value.
constexpr size_t kMaximumReproActionPropertyValueBytes = 64 * 1024;

/// Maximum aggregate decoded string bytes accepted while parsing one replay.
constexpr size_t kMaximumReproRetainedStringBytes = 24 * 1024 * 1024;

/// Maximum aggregate structural scan work accepted while parsing one replay.
constexpr size_t kMaximumReproScanWorkBytes = 128 * 1024 * 1024;

/// Maximum number of frames accepted from one replay file.
constexpr size_t kMaximumReproFrames = 10'000;

/// Maximum number of frames that one untrusted replay may execute.
constexpr size_t kMaximumReproPlaybackFrames = 1'024;

/// Maximum aggregate physical-pixel frames that one replay may request.
constexpr size_t kMaximumReproPixelFrames = 128 * 1024 * 1024;

/// Maximum aggregate physical-pixel frame metadata accepted while parsing one replay.
///
/// Parsing does not allocate a surface per frame. This larger, still finite ceiling preserves
/// compatibility with archived recordings that callers compact before playback; execution always
/// enforces the stricter kMaximumReproPixelFrames limit.
constexpr size_t kMaximumParsedReproPixelFrames = 8ULL * 1024 * 1024 * 1024;

/// Maximum number of actions or events accepted in one frame.
constexpr size_t kMaximumReproItemsPerFrame = 1'024;

/// Maximum combined number of actions and events accepted from one replay file.
constexpr size_t kMaximumReproItems = 100'000;

/// Maximum accepted logical window dimension in replay metadata and resize events.
constexpr int kMaximumReproDimension = 8'192;

/// Maximum accepted physical-pixel dimension derived from replay metadata.
constexpr int kMaximumReproPixelDimension = 8'192;

/// Maximum accepted physical-pixel area derived from replay metadata (64 MiB RGBA).
constexpr size_t kMaximumReproPixels = 16 * 1024 * 1024;

/// Maximum accepted device-pixel ratio in replay metadata and viewport snapshots.
constexpr double kMaximumReproDevicePixelRatio = 4.0;

/// Maximum accepted duration of a paced replay.
constexpr double kMaximumReproDurationSeconds = 30.0;

/// Maximum accepted time step for one replay frame.
constexpr double kMaximumReproDeltaMilliseconds = 5'000.0;

/// Maximum number of mouse buttons recorded. Matches ImGui's
/// `ImGuiMouseButton_COUNT`.
constexpr int kMaxMouseButtons = 5;

/// Snapshot of the editor viewport used to map window coordinates into
/// SVG-document coordinates.
struct ReproViewport {
  /// Horizontal origin of the editor pane in logical window coordinates.
  double paneOriginX = 0.0;
  /// Vertical origin of the editor pane in logical window coordinates.
  double paneOriginY = 0.0;
  /// Editor pane width in logical window coordinates.
  double paneSizeW = 0.0;
  /// Editor pane height in logical window coordinates.
  double paneSizeH = 0.0;
  /// Physical pixels per logical window pixel.
  double devicePixelRatio = 1.0;
  /// Scale from document coordinates to logical window coordinates.
  double zoom = 1.0;
  /// Document-space horizontal coordinate anchored at \ref panScreenX.
  double panDocX = 0.0;
  /// Document-space vertical coordinate anchored at \ref panScreenY.
  double panDocY = 0.0;
  /// Logical window X coordinate of \ref panDocX.
  double panScreenX = 0.0;
  /// Logical window Y coordinate of \ref panDocY.
  double panScreenY = 0.0;
  /// Horizontal origin of the document viewBox.
  double viewBoxX = 0.0;
  /// Vertical origin of the document viewBox.
  double viewBoxY = 0.0;
  /// Width of the document viewBox.
  double viewBoxW = 0.0;
  /// Height of the document viewBox.
  double viewBoxH = 0.0;

  /**
   * Compare two recorded viewport snapshots.
   * @param lhs First snapshot.
   * @param rhs Second snapshot.
   * @return True when every recorded field matches.
   */
  friend bool operator==(const ReproViewport& lhs, const ReproViewport& rhs) = default;
};

/// Hit-test checkpoint captured at mouse-down time.
struct ReproHit {
  /// `id` attribute of the hit element, or empty if none.
  std::string id;
  /// Tag name of the hit element, or empty if none.
  std::string tag;
  /// Document-order index of the hit element, or `-1` if unspecified.
  int docOrderIndex = -1;
  /// True when the click landed on empty space.
  bool empty = false;

  /**
   * Compare two recorded hit-test checkpoints.
   * @param lhs First checkpoint.
   * @param rhs Second checkpoint.
   * @return True when every recorded field matches.
   */
  friend bool operator==(const ReproHit& lhs, const ReproHit& rhs) = default;
};

/// One semantic editor action that fired within a frame. MCP-generated repros
/// use actions for deterministic operations that are not raw pointer input,
/// such as selecting the Pen tool or changing active paint.
struct ReproAction {
  /// Semantic action types supported by the replay format.
  enum class Kind {
    SetActiveTool,
    SetStyleProperty,
    CommitPenPath,
  };

  /// Action kind.
  Kind kind = Kind::SetActiveTool;
  /// Tool id for the \ref ReproAction::Kind `SetActiveTool` action, e.g. `"select"` or `"pen"`.
  std::string tool;
  /// CSS property name for the \ref ReproAction::Kind `SetStyleProperty` action, e.g. `"fill"`.
  std::string propertyName;
  /// CSS property value for the \ref ReproAction::Kind `SetStyleProperty` action, e.g. `"#ff0000"`.
  std::string propertyValue;

  /**
   * Compare two recorded semantic actions.
   * @param lhs First action.
   * @param rhs Second action.
   * @return True when the kinds and payloads match.
   */
  friend bool operator==(const ReproAction& lhs, const ReproAction& rhs) = default;
};

/// One discrete event that fired within a frame. Frame-state
/// (mouse position, button mask) lives on the owning frame record;
/// this captures only events that can't be reconstructed from
/// continuous state (key presses, character input, wheel deltas,
/// resizes).
struct ReproEvent {
  /// Discrete input event types supported by the replay format.
  enum class Kind {
    MouseDown,
    MouseUp,
    KeyDown,
    KeyUp,
    Char,
    Wheel,
    Resize,
    Focus,
  };
  /// Type of this discrete event.
  Kind kind = Kind::MouseDown;
  /// Mouse button index for MouseDown/MouseUp: 0 left, 1 right, 2 middle.
  int mouseButton = 0;
  /// ImGui key enum value for KeyDown/KeyUp, stored as an int without including imgui.h.
  int key = 0;
  /// Ctrl/Shift/Alt/Super flags packed into bits 0-3, respectively.
  int modifiers = 0;
  /// UTF-32 code point for Char events.
  std::uint32_t codepoint = 0;
  /// Horizontal wheel delta for Wheel events.
  float wheelDeltaX = 0.0f;
  /// Vertical wheel delta for Wheel events.
  float wheelDeltaY = 0.0f;
  /// Logical window width for Resize events, before DPI scaling.
  int width = 0;
  /// Logical window height for Resize events, before DPI scaling.
  int height = 0;
  /// Focus on/off for Focus events.
  bool focusOn = true;
  /// Hit-test checkpoint for `MouseDown` events.
  std::optional<ReproHit> hit;
};

/// One frame's snapshot: continuous input state + any discrete events
/// that fired during the frame.
struct ReproFrame {
  /// Monotonic frame index starting at 0.
  std::uint64_t index = 0;
  /// Seconds since the recording started.
  double timestampSeconds = 0.0;
  /// ImGui wall-clock delta-time value that the frame advanced by, in
  /// milliseconds. Replayer uses this to set `ImGuiIO::DeltaTime` before
  /// `ImGui::NewFrame()`.
  double deltaMs = 0.0;
  /// Optional post-`ImGui::NewFrame()` clamped delta in milliseconds used for
  /// typematic key repeat when a previous-frame stall was clamped; defaults to
  /// `deltaMs` when absent.
  std::optional<double> repeatDeltaMs;
  /// Current mouse position in logical window coordinates.
  double mouseX = 0.0;
  /// Current vertical mouse position in logical window coordinates.
  double mouseY = 0.0;
  /// Current mouse position in SVG-document coordinates.
  std::optional<double> mouseDocX;
  /// Current vertical mouse position in SVG-document coordinates.
  std::optional<double> mouseDocY;
  /// Bitmask of currently-held mouse buttons. Bit N set means button N down.
  int mouseButtonMask = 0;
  /// Current modifier bitmask (see `ReproEvent::modifiers`).
  int modifiers = 0;
  /// Viewport snapshot captured for this frame.
  std::optional<ReproViewport> viewport;
  /// Semantic editor actions applied at the start of this frame.
  std::vector<ReproAction> actions;
  /// Discrete events that fired during this frame, in arrival order.
  std::vector<ReproEvent> events;
};

/// Optional pixel crop attached to a replay expectation.
struct ReproExpectedCrop {
  /// Left edge in the expectation crop mode's pixel coordinate space.
  int x = 0;
  /// Top edge in the expectation crop mode's pixel coordinate space.
  int y = 0;
  /// Width in pixels.
  int width = 0;
  /// Height in pixels.
  int height = 0;

  /**
   * Compare two recorded crop rectangles.
   * @param lhs First crop.
   * @param rhs Second crop.
   * @return True when all four crop fields match.
   */
  friend bool operator==(const ReproExpectedCrop& lhs, const ReproExpectedCrop& rhs) = default;
};

/// What a curated replay fixture is expected to prove.
enum class ReproExpectationProofKind {
  PresentedPixels,
  ActiveDragAlignment,
  Selection,
  WorkerLiveness,
};

/// Human-reviewed expectation metadata for important replay fixtures.
struct ReproExpectation {
  /// Kind of proof this fixture expectation encodes.
  ReproExpectationProofKind proofKind = ReproExpectationProofKind::PresentedPixels;
  /// Left-mouse-down ordinal that identifies the representative click.
  int leftMouseDownOrdinal = 0;
  /// Frame offset after the representative left-mouse-down.
  int frameOffsetAfterLeftMouseDown = 0;
  /// Inclusive accepted frame window for the representative presented frame.
  int minFrameIndex = 0;
  /// Inclusive upper bound for the representative presented frame.
  int maxFrameIndex = 0;
  /// CSS selector for the element whose interaction the fixture represents.
  std::string targetSelector;
  /// Crop mode to use when producing human-reviewable screenshots.
  std::string cropMode;
  /// Optional crop inside the selected crop mode.
  std::optional<ReproExpectedCrop> cropRect;
  /// Active drag frame that should be captured before mouseup.
  std::optional<int> activeFrameIndex;
  /// Frame to compare against the active frame.
  std::optional<int> comparisonFrameIndex;
  /// Expected final selection label for selection/liveness fixtures.
  std::optional<std::string> expectedSelectionLabel;
  /// First frame in a status-liveness assertion window.
  std::optional<int> statusStartFrameIndex;
  /// Last frame in a status-liveness assertion window.
  std::optional<int> statusMaxFrameIndex;
  /// Status substring that must not persist through the assertion window.
  std::optional<std::string> forbiddenStatusSubstring;

  /**
   * Compare two curated replay expectations.
   * @param lhs First expectation.
   * @param rhs Second expectation.
   * @return True when every expected field matches.
   */
  friend bool operator==(const ReproExpectation& lhs, const ReproExpectation& rhs) = default;
};

/// Session-level metadata captured at recording start.
struct ReproMetadata {
  /// Path to the SVG being edited when recording started. Relative or
  /// absolute; replayers use this as the fallback when no embedded source
  /// snapshot is available.
  std::string svgPath;
  /// Basename of the originally opened SVG path. Informational and
  /// useful when the embedded source has been detached from the path.
  std::string svgBasename;
  /// Stable hash of \ref svgSource when embedded. Prefix identifies
  /// the hash algorithm, e.g. `fnv1a64:0123456789abcdef`.
  std::string svgContentHash;
  /// Optional embedded SVG source snapshot. Replayers prefer this when
  /// no explicit SVG path override is provided, so repros can remain
  /// deterministic even if the original file changes later.
  std::optional<std::string> svgSource;
  /// File format version read from the metadata line, or the current version for new files. The
  /// writer preserves it, so a rewritten older recording keeps replaying the way it was recorded.
  int formatVersion = kReproFileVersion;
  /// Logical window size at start. Replayer sets this on its mock window.
  int windowWidth = 0;
  /// Logical window height at start, before DPI scaling.
  int windowHeight = 0;
  /// HiDPI display scale at start (`io.DisplayFramebufferScale.x`).
  double displayScale = 1.0;
  /// Legacy composited-mode metadata kept for old `.rnr` compatibility.
  bool experimentalMode = false;
  /// Absolute wall-clock timestamp when recording started, ISO-8601.
  /// Informational only; not used by the player.
  std::string startedAtIso8601;
  /// Optional expected frame/crop metadata for curated regression fixtures.
  std::optional<ReproExpectation> expect;
};

/// In-memory form of a loaded or in-progress recording.
struct ReproFile {
  /// Session metadata recorded before the first frame.
  ReproMetadata metadata;
  /// Ordered input frames and semantic actions.
  std::vector<ReproFrame> frames;
};

/// Ambient capabilities granted while replaying an untrusted recording.
struct ReproReplaySecurityPolicy {
  /// Recorded keyboard and pointer input must never invoke open/save/export filesystem actions.
  bool allowEditorFileSystemActions = false;
  /// Recorded clipboard shortcuts must use an isolated in-memory clipboard.
  bool allowHostClipboardAccess = false;
  /// Recorded display metadata must never become the editor's writable current file path.
  bool preserveRecordedPathAsCurrentFile = false;
};

/// Security policy applied by all untrusted replay entry points.
inline constexpr ReproReplaySecurityPolicy kUntrustedReproReplaySecurityPolicy{};

/// SVG source loaded from a replay-relative path.
struct ReproSvgFile {
  std::filesystem::path path;  ///< Resolved display path beneath the replay directory.
  std::string contents;        ///< Bounded SVG source bytes.
};

/// Maximum byte length accepted for a replay-relative SVG path.
inline constexpr std::size_t kMaximumReproSvgPathBytes = 4096;
/// Maximum number of components accepted for a replay-relative SVG path.
inline constexpr std::size_t kMaximumReproSvgPathComponents = 256;

/**
 * Return a bounded display-only name for replay SVG metadata without constructing a native path.
 *
 * Directory components, absolute roots, invalid UTF-8, and embedded NULs are discarded. The
 * returned value is informational only and must not be used as a current/save path.
 */
[[nodiscard]] std::string ReproSvgDisplayName(const ReproMetadata& metadata);

/**
 * Returns whether a recorded SVG path is a safe replay-directory-relative path.
 *
 * Absolute paths, empty paths, and any parent-directory component are rejected. This validation
 * is also applied while parsing legacy replay metadata that lacks an embedded SVG snapshot.
 *
 * @param path Recorded path from replay metadata.
 * @return True when the path is safe for replay-directory-relative resolution.
 */
[[nodiscard]] bool IsSafeReproSvgPath(std::string_view path);

/**
 * Read a recorded SVG through a descriptor-rooted sandbox beneath the replay directory.
 *
 * Symlinks and other filesystem objects that could escape or block the read are rejected.
 * Explicit caller-supplied SVG overrides do not use this function and remain unrestricted.
 *
 * @param rnrPath Path to the replay file.
 * @param recordedSvgPath Replay metadata path, relative to the replay directory.
 * @return The bounded SVG source and resolved path, or nullopt on any containment/read failure.
 */
[[nodiscard]] std::optional<ReproSvgFile> ReadReproSvgFile(const std::filesystem::path& rnrPath,
                                                           std::string_view recordedSvgPath);

/// Serialize `file` to the given path in NDJSON form. Returns `true`
/// on success; on failure writes an error message to `stderr` and
/// returns `false`. Atomic: writes to `path.tmp` then renames over
/// `path`, so a crash mid-write never truncates an existing file.
[[nodiscard]] bool WriteReproFile(const std::filesystem::path& path, const ReproFile& file);

/// Parse an in-memory NDJSON repro document.
[[nodiscard]] std::optional<ReproFile> ParseReproFile(std::string_view contents);

/// Parse an NDJSON repro file. Returns `std::nullopt` on any error
/// (file missing, version mismatch, malformed line); writes details
/// to `stderr`. When reading a v1 file, the v2-only fields stay
/// default-constructed.
[[nodiscard]] std::optional<ReproFile> ReadReproFile(const std::filesystem::path& path);

}  // namespace donner::editor::repro
