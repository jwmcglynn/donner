#pragma once
/// @file

#include <cstdint>

#include "donner/base/Vector2.h"

namespace donner::css {

/// The kind of output a document is presented on, matched by CSS media types.
enum class MediaType : std::uint8_t {
  Screen,  ///< Matches the `screen` media type.
  Print,   ///< Matches the `print` media type.
};

/// The color scheme that the user prefers, matched by the `prefers-color-scheme` media feature.
enum class ColorScheme : std::uint8_t {
  Light,  ///< Matches `(prefers-color-scheme: light)`.
  Dark,   ///< Matches `(prefers-color-scheme: dark)`.
};

/// The parts of a media environment that a host chooses, apart from the viewport size.
struct MediaSettings {
  MediaType mediaType = MediaType::Screen;       ///< Output media type.
  ColorScheme colorScheme = ColorScheme::Light;  ///< Preferred color scheme.
  /// Device pixels per CSS pixel, matched by the `resolution` media feature. Greater than zero;
  /// infinity matches `infinite`, for output such as vector graphics.
  double resolution = 1.0;

  /// Equality operator.
  bool operator==(const MediaSettings& other) const = default;
};

/// Everything a CSS media query is evaluated against.
struct MediaEnvironment {
  MediaSettings settings;  ///< Host settings.
  /// Size of the initial viewport in CSS pixels, matched by features such as `width`. The default
  /// is the size of a document that has no canvas size of its own.
  Vector2d viewportSize = Vector2d(512.0, 512.0);

  /// Equality operator.
  bool operator==(const MediaEnvironment& other) const {
    return settings == other.settings && viewportSize.x == other.viewportSize.x &&
           viewportSize.y == other.viewportSize.y;
  }
};

}  // namespace donner::css
