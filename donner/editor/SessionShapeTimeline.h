#pragma once
/// @file

#include <chrono>
#include <optional>
#include <span>
#include <string>

#include "donner/base/Box.h"

namespace donner::editor {

/// An authored SVG revision and the time when it first appeared.
struct SessionArtworkRevision {
  std::chrono::milliseconds time;
  std::string source;
};

/// Artwork and logical top-left position of the installed cursor.
struct SessionCursorSample {
  std::string asset;
  Vector2d origin;
};

/// Camera and clipping for one presentation sample.
struct SessionCameraSample {
  std::chrono::milliseconds time;
  Box2d crop;
  Box2d art;
  std::optional<std::size_t> revision;
  bool checkerboard = false;
  std::optional<SessionCursorSample> cursor;
};

/// Emit inline shape trees with SMIL tracks for geometry, transforms and paint.
/// @param revisions Ordered artwork edits.
/// @param first Recording origin.
/// @param duration Loop duration.
std::string AnimateSessionShapes(std::span<const SessionArtworkRevision> revisions,
                                 std::span<const SessionCameraSample> cameras, const Box2d& bounds,
                                 std::chrono::milliseconds first,
                                 std::chrono::milliseconds duration);

/// Emit one moving SVG use element for each cursor variant seen in the capture.
std::string AnimateSessionPointers(std::span<const SessionCameraSample> cameras,
                                   const Box2d& bounds, std::chrono::milliseconds first,
                                   std::chrono::milliseconds duration);

}  // namespace donner::editor
