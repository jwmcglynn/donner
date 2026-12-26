#pragma once
/// @file

#include <cstdint>
#include <optional>
#include <ostream>
#include <span>
#include <variant>
#include <vector>

#include "donner/base/Length.h"
#include "donner/base/ParseResult.h"
#include "donner/css/Color.h"
#include "donner/css/ComponentValue.h"
#include "donner/svg/graph/Reference.h"
#include "donner/svg/properties/ClipPath.h"

namespace donner::svg {

/// Maximum number of mask layers accepted in a single mask property value.
inline constexpr std::size_t kMaxMaskLayers = 64;

/// Maximum number of color stops accepted in a single CSS gradient mask image.
inline constexpr std::size_t kMaxCssGradientStops = 256;

/// `mask-mode` value for a single CSS mask layer.
enum class MaskMode : std::uint8_t {
  MatchSource,  //!< `match-source`: `<mask>` uses its `mask-type`; `<image>` uses alpha.
  Luminance,    //!< `luminance`: mask coverage comes from luminance.
  Alpha,        //!< `alpha`: mask coverage comes from alpha.
};

/// `mask-composite` operator for a single CSS mask layer.
enum class MaskComposite : std::uint8_t {
  Add,        //!< `add`: Porter-Duff source-over.
  Subtract,   //!< `subtract`: Porter-Duff source-out.
  Intersect,  //!< `intersect`: Porter-Duff source-in.
  Exclude,    //!< `exclude`: Porter-Duff xor.
};

/// Single-axis repeat keyword for `mask-repeat`.
enum class MaskRepeatKeyword : std::uint8_t {
  Repeat,    //!< `repeat`
  Space,     //!< `space`
  Round,     //!< `round`
  NoRepeat,  //!< `no-repeat`
};

/// Two-axis `mask-repeat` value for a single CSS mask layer.
struct MaskRepeat {
  MaskRepeatKeyword x = MaskRepeatKeyword::Repeat;  //!< Horizontal tiling mode.
  MaskRepeatKeyword y = MaskRepeatKeyword::Repeat;  //!< Vertical tiling mode.
  bool operator==(const MaskRepeat&) const = default;
};

/// `<geometry-box>` value for `mask-origin` and `mask-clip`, plus `NoClip` for `mask-clip`.
enum class MaskGeometryBox : std::uint8_t {
  BorderBox,   //!< `border-box` (maps to stroke-box in SVG).
  PaddingBox,  //!< `padding-box` (maps to fill-box in SVG).
  ContentBox,  //!< `content-box` (maps to fill-box in SVG).
  FillBox,     //!< `fill-box` (object bounding box).
  StrokeBox,   //!< `stroke-box` (stroke bounding box).
  ViewBox,     //!< `view-box` (nearest SVG viewport).
  NoClip,      //!< `no-clip` (valid only for `mask-clip`).
};

/// `mask-position` for one layer; defaults to `0% 0%` (top-left) per CSS Masking 1.
struct MaskPosition {
  /// Horizontal position (default 0% from left).
  RadialClipPath::Position x{Lengthd(0.0, Lengthd::Unit::Percent), false};
  /// Vertical position (default 0% from top).
  RadialClipPath::Position y{Lengthd(0.0, Lengthd::Unit::Percent), false};
  bool operator==(const MaskPosition&) const = default;

  /// Construct a centered position (`50% 50%`), used as the default for radial-gradient centers
  /// and omitted axes in single-value `<position>` syntax.
  static MaskPosition Center() {
    return MaskPosition{
        RadialClipPath::Position{Lengthd(50.0, Lengthd::Unit::Percent), false},
        RadialClipPath::Position{Lengthd(50.0, Lengthd::Unit::Percent), false},
    };
  }
};

/// `mask-size` for one layer; defaults to `auto auto`.
struct MaskSize {
  /// Sizing mode.
  enum class Mode : std::uint8_t {
    Lengths,  //!< Explicit width and height (`std::nullopt` means `auto`).
    Cover,    //!< `cover`
    Contain,  //!< `contain`
  };

  Mode mode = Mode::Lengths;      //!< Sizing mode.
  std::optional<Lengthd> width;   //!< Explicit width, or `std::nullopt` for `auto`.
  std::optional<Lengthd> height;  //!< Explicit height, or `std::nullopt` for `auto`.
  bool operator==(const MaskSize&) const = default;
};

/// A single CSS gradient color stop.
struct CssGradientStop {
  css::Color color = css::Color(css::RGBA(0, 0, 0, 0));  //!< Stop color.
  std::optional<Lengthd> position;                       //!< Optional stop position.
  bool operator==(const CssGradientStop&) const = default;
};

/// Parsed CSS `linear-gradient()` or `repeating-linear-gradient()` image.
struct CssLinearGradient {
  /// How the gradient line direction was authored.
  enum class DirectionKind : std::uint8_t {
    Angle,           //!< Explicit angle in degrees (CSS clockwise from up; 180deg = to bottom).
    ToSideOrCorner,  //!< `to <side-or-corner>` resolved against the concrete tile aspect ratio.
  };

  bool repeating = false;                              //!< True for `repeating-linear-gradient()`.
  DirectionKind directionKind = DirectionKind::Angle;  //!< Direction representation.
  double angleDeg = 180.0;                             //!< Angle in degrees when `Angle`.
  int toX = 0;                                         //!< -1 left, 0 none, +1 right.
  int toY = 1;                                         //!< -1 top, 0 none, +1 bottom.
  std::vector<CssGradientStop> stops;                  //!< Color stops (at least 2).
  bool operator==(const CssLinearGradient&) const = default;
};

/// Parsed CSS `radial-gradient()` or `repeating-radial-gradient()` image.
struct CssRadialGradient {
  /// Ending shape.
  enum class Shape : std::uint8_t {
    Ellipse,  //!< `ellipse` (default).
    Circle,   //!< `circle`.
  };

  /// Extent sizing mode.
  enum class Extent : std::uint8_t {
    FarthestCorner,  //!< `farthest-corner` (default).
    ClosestSide,     //!< `closest-side`.
    FarthestSide,    //!< `farthest-side`.
    ClosestCorner,   //!< `closest-corner`.
    Explicit,        //!< Explicit length/percentage radii.
  };

  bool repeating = false;                        //!< True for `repeating-radial-gradient()`.
  Shape shape = Shape::Ellipse;                  //!< Ending shape.
  Extent extent = Extent::FarthestCorner;        //!< Extent mode.
  std::optional<Lengthd> radiusX;                //!< Horizontal radius when `Explicit`.
  std::optional<Lengthd> radiusY;                //!< Vertical radius when `Explicit` ellipse.
  MaskPosition center = MaskPosition::Center();  //!< Center position (default 50% 50%).
  std::vector<CssGradientStop> stops;            //!< Color stops (at least 2).
  bool operator==(const CssRadialGradient&) const = default;
};

/// A single `<mask-reference>` in `mask-image`: `none`, `url(...)`, or a CSS gradient `<image>`.
struct MaskImageSource {
  /// Represents the `none` keyword.
  struct None {
    bool operator==(const None&) const = default;
  };

  std::variant<None, Reference, CssLinearGradient, CssRadialGradient> value = None{};

  /// Default constructs `none`.
  MaskImageSource() = default;
  /// Construct a URL mask reference.
  explicit MaskImageSource(Reference ref) : value(std::move(ref)) {}
  /// Construct a CSS linear gradient mask image.
  explicit MaskImageSource(CssLinearGradient gradient) : value(std::move(gradient)) {}
  /// Construct a CSS radial gradient mask image.
  explicit MaskImageSource(CssRadialGradient gradient) : value(std::move(gradient)) {}

  /// True when this layer is `none`.
  bool isNone() const { return std::holds_alternative<None>(value); }

  bool operator==(const MaskImageSource&) const = default;
};

/// Result of parsing the `mask` shorthand into its eight longhand lists.
struct ParsedMaskShorthand {
  std::vector<MaskImageSource> images;
  std::vector<MaskMode> modes;
  std::vector<MaskRepeat> repeats;
  std::vector<MaskPosition> positions;
  std::vector<MaskGeometryBox> clips;
  std::vector<MaskGeometryBox> origins;
  std::vector<MaskSize> sizes;
  std::vector<MaskComposite> composites;
};

/// Stream formatting helpers for diagnostics and tests.
std::ostream& operator<<(std::ostream& os, MaskMode mode);
std::ostream& operator<<(std::ostream& os, MaskComposite composite);
std::ostream& operator<<(std::ostream& os, MaskRepeatKeyword keyword);
std::ostream& operator<<(std::ostream& os, const MaskRepeat& repeat);
std::ostream& operator<<(std::ostream& os, MaskGeometryBox box);
std::ostream& operator<<(std::ostream& os, const MaskPosition& position);
std::ostream& operator<<(std::ostream& os, const MaskSize& size);
std::ostream& operator<<(std::ostream& os, const MaskImageSource& source);
std::ostream& operator<<(std::ostream& os, const std::vector<MaskImageSource>& values);
std::ostream& operator<<(std::ostream& os, const std::vector<MaskMode>& values);
std::ostream& operator<<(std::ostream& os, const std::vector<MaskRepeat>& values);
std::ostream& operator<<(std::ostream& os, const std::vector<MaskPosition>& values);
std::ostream& operator<<(std::ostream& os, const std::vector<MaskGeometryBox>& values);
std::ostream& operator<<(std::ostream& os, const std::vector<MaskSize>& values);
std::ostream& operator<<(std::ostream& os, const std::vector<MaskComposite>& values);

/// Parse a `mask-image` comma-separated list.
ParseResult<std::vector<MaskImageSource>> ParseMaskImageList(
    std::span<const css::ComponentValue> components);

/// Parse a `mask-mode` comma-separated list.
ParseResult<std::vector<MaskMode>> ParseMaskModeList(
    std::span<const css::ComponentValue> components);

/// Parse a `mask-repeat` comma-separated list.
ParseResult<std::vector<MaskRepeat>> ParseMaskRepeatList(
    std::span<const css::ComponentValue> components);

/// Parse a `mask-position` comma-separated list.
ParseResult<std::vector<MaskPosition>> ParseMaskPositionList(
    std::span<const css::ComponentValue> components);

/// Parse a `mask-clip` comma-separated list (accepts `no-clip`).
ParseResult<std::vector<MaskGeometryBox>> ParseMaskClipList(
    std::span<const css::ComponentValue> components);

/// Parse a `mask-origin` comma-separated list (rejects `no-clip`).
ParseResult<std::vector<MaskGeometryBox>> ParseMaskOriginList(
    std::span<const css::ComponentValue> components);

/// Parse a `mask-size` comma-separated list.
ParseResult<std::vector<MaskSize>> ParseMaskSizeList(
    std::span<const css::ComponentValue> components);

/// Parse a `mask-composite` comma-separated list.
ParseResult<std::vector<MaskComposite>> ParseMaskCompositeList(
    std::span<const css::ComponentValue> components);

/// Parse the `mask` shorthand (`<mask-layer>#`) into its eight longhand lists.
ParseResult<ParsedMaskShorthand> ParseMaskShorthand(
    std::span<const css::ComponentValue> components);

}  // namespace donner::svg
