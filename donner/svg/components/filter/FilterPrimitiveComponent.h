#pragma once
/// @file

#include <optional>
#include <string_view>
#include <utility>
#include <vector>

#include "donner/base/EcsRegistry.h"
#include "donner/base/Length.h"
#include "donner/base/RcString.h"
#include "donner/base/Vector2.h"
#include "donner/css/Color.h"
#include "donner/svg/components/filter/FilterGraph.h"
#include "donner/svg/core/CompositeOperator.h"
#include "donner/svg/core/MixBlendMode.h"
#include "donner/svg/core/PreserveAspectRatio.h"
#include "donner/svg/properties/Property.h"
#include "donner/svg/properties/PropertyParsing.h"

namespace donner::svg::components {

/**
 * Replace \p value with \p animated if an animation of that field is active.
 *
 * @param value Authored field, which may itself be optional.
 * @param animated Animated override, if active.
 */
template <typename Field, typename Value>
void OverlayAnimatedValue(Field& value, const std::optional<Value>& animated) {
  if (animated) {
    value = *animated;
  }
}

/**
 * Replace \p x and \p y with \p animated if an animation of their number pair is active.
 *
 * @param x First authored number.
 * @param y Second authored number.
 * @param animated Animated pair, if active.
 */
inline void OverlayAnimatedPair(double& x, double& y, const std::optional<Vector2d>& animated) {
  if (animated) {
    x = animated->x;
    y = animated->y;
  }
}

/**
 * Return \p base overlaid with the active \p Animated overrides of \p entity, if any.
 *
 * @tparam Animated Component holding the active overrides, with an `applyTo` for \p Base.
 * @param registry Document storage.
 * @param entity Element that owns \p base.
 * @param base Authored parameters.
 */
template <typename Animated, typename Base>
Base PresentedFilterParameters(const Registry& registry, Entity entity, Base base) {
  if (const auto* animated = registry.try_get<Animated>(entity)) {
    return animated->applyTo(std::move(base));
  }
  return base;
}

/**
 * Parameters for \ref SVGFilterPrimitiveStandardAttributes.
 */
struct FilterPrimitiveComponent {
  std::optional<Lengthd> x;       ///< The x-coordinate of the filter region.
  std::optional<Lengthd> y;       ///< The y-coordinate of the filter region.
  std::optional<Lengthd> width;   ///< The width of the filter region.
  std::optional<Lengthd> height;  ///< The height of the filter region.

  /// Name of the filter primitive, which enables it to be used as a reference for subsequent filter
  /// primitives under the same \ref xml_filter element.
  std::optional<RcString> result;

  /// The input specification for this filter primitive. Parsed from the `in` attribute.
  /// When nullopt, defaults to Previous (output of preceding primitive, or SourceGraphic for the
  /// first).
  std::optional<FilterInput> in;

  /// The second input specification for two-input primitives (e.g., feComposite, feBlend).
  /// Parsed from the `in2` attribute.
  std::optional<FilterInput> in2;
};

/**
 * Active SMIL animation overrides for \ref SVGFilterPrimitiveStandardAttributes (`result`, `in`,
 * `in2`). An animated primitive region (`x`, `y`, `width`, `height`) depends on the filtered
 * element, so it is sampled for each use of the filter.
 */
struct AnimatedFilterPrimitiveComponent {
  std::optional<RcString> result;  ///< Animated `result` override, if active.
  std::optional<FilterInput> in;   ///< Animated `in` override, if active.
  std::optional<FilterInput> in2;  ///< Animated `in2` override, if active.

  /// Return \p base overlaid with any active animated primitive attributes.
  FilterPrimitiveComponent applyTo(FilterPrimitiveComponent base) const {
    OverlayAnimatedValue(base.result, result);
    OverlayAnimatedValue(base.in, in);
    OverlayAnimatedValue(base.in2, in2);
    return base;
  }
};

/**
 * Parameters for \ref SVGFEGaussianBlurElement.
 */
struct FEGaussianBlurComponent {
  /// Edge handling mode for the blur.
  enum class EdgeMode : std::uint8_t {
    None,       ///< Treat out-of-bounds pixels as transparent black.
    Duplicate,  ///< Clamp to nearest edge pixel.
    Wrap,       ///< Wrap around (modular arithmetic).
  };

  double stdDeviationX = 0.0;  ///< The standard deviation of the Gaussian blur in the x direction.
  double stdDeviationY = 0.0;  ///< The standard deviation of the Gaussian blur in the y direction.
  EdgeMode edgeMode = EdgeMode::None;  ///< Edge handling mode (default: none).
};

/**
 * Active SMIL animation overrides for \ref SVGFEGaussianBlurElement (`stdDeviation`, `edgeMode`).
 */
struct AnimatedFEGaussianBlurComponent {
  std::optional<Vector2d> stdDeviation;                       ///< Animated standard deviations.
  std::optional<FEGaussianBlurComponent::EdgeMode> edgeMode;  ///< Animated edge mode.

  /// Return \p base overlaid with any active animated Gaussian blur parameters.
  FEGaussianBlurComponent applyTo(FEGaussianBlurComponent base) const {
    OverlayAnimatedPair(base.stdDeviationX, base.stdDeviationY, stdDeviation);
    OverlayAnimatedValue(base.edgeMode, edgeMode);
    return base;
  }
};

/**
 * Parameters for \ref SVGFEFloodElement.
 */
struct FEFloodComponent {
  /// The flood fill color, defaults to black.
  Property<css::Color> floodColor{"flood-color", []() -> std::optional<css::Color> {
                                    return css::Color(css::RGBA(0, 0, 0, 0xFF));
                                  }};

  /// The flood fill opacity, defaults to 1. Range is [0, 1].
  Property<double> floodOpacity{"flood-opacity", []() -> std::optional<double> { return 1.0; }};
};

/**
 * Parameters for \ref SVGFEOffsetElement.
 */
struct FEOffsetComponent {
  double dx = 0.0;  ///< The horizontal offset.
  double dy = 0.0;  ///< The vertical offset.
};

/**
 * Active SMIL animation overrides for \ref SVGFEOffsetElement (`dx`, `dy`).
 */
struct AnimatedFEOffsetComponent {
  std::optional<double> dx;  ///< Animated horizontal offset, if active.
  std::optional<double> dy;  ///< Animated vertical offset, if active.

  /// Return \p base overlaid with any active animated offset coordinates.
  FEOffsetComponent applyTo(FEOffsetComponent base) const {
    OverlayAnimatedValue(base.dx, dx);
    OverlayAnimatedValue(base.dy, dy);
    return base;
  }
};

/**
 * Parameters for \ref SVGFECompositeElement.
 */
struct FECompositeComponent {
  /// Porter-Duff compositing operator.
  using Operator = CompositeOperator;

  Operator op = Operator::Over;  ///< Compositing operator.
  double k1 = 0.0;               ///< Arithmetic coefficient k1.
  double k2 = 0.0;               ///< Arithmetic coefficient k2.
  double k3 = 0.0;               ///< Arithmetic coefficient k3.
  double k4 = 0.0;               ///< Arithmetic coefficient k4.

  /**
   * Parse an `operator` attribute value.
   *
   * @param value Attribute value.
   * @return The operator, or the initial value `over` if \p value is not one of the keywords.
   */
  static Operator OperatorFromAttribute(std::string_view value);
};

/**
 * Active SMIL animation overrides for \ref SVGFECompositeElement (`operator`, `k1`, `k2`, `k3`,
 * `k4`).
 */
struct AnimatedFECompositeComponent {
  std::optional<CompositeOperator> op;  ///< Animated `operator` override, if active.
  std::optional<double> k1;             ///< Animated `k1` override, if active.
  std::optional<double> k2;             ///< Animated `k2` override, if active.
  std::optional<double> k3;             ///< Animated `k3` override, if active.
  std::optional<double> k4;             ///< Animated `k4` override, if active.

  /// Return \p base overlaid with the active overrides.
  FECompositeComponent applyTo(FECompositeComponent base) const {
    OverlayAnimatedValue(base.op, op);
    OverlayAnimatedValue(base.k1, k1);
    OverlayAnimatedValue(base.k2, k2);
    OverlayAnimatedValue(base.k3, k3);
    OverlayAnimatedValue(base.k4, k4);
    return base;
  }
};

/**
 * Parameters for \ref SVGFEColorMatrixElement.
 */
struct FEColorMatrixComponent {
  /// Matrix type.
  enum class Type : std::uint8_t {
    Matrix,            ///< 5x4 color matrix (20 values).
    Saturate,          ///< Single value 0..1.
    HueRotate,         ///< Angle in degrees.
    LuminanceToAlpha,  ///< No values.
  };

  Type type = Type::Matrix;    ///< Matrix type.
  std::vector<double> values;  ///< Matrix values (interpretation depends on type).
};

/**
 * Active SMIL animation overrides for \ref SVGFEColorMatrixElement (`type`, `values`).
 */
struct AnimatedFEColorMatrixComponent {
  std::optional<FEColorMatrixComponent::Type> type;  ///< Animated `type` override, if active.
  std::optional<std::vector<double>> values;         ///< Animated `values` override, if active.

  /// Return \p base overlaid with the active overrides.
  FEColorMatrixComponent applyTo(FEColorMatrixComponent base) const {
    OverlayAnimatedValue(base.type, type);
    OverlayAnimatedValue(base.values, values);
    return base;
  }
};

/**
 * Parameters for \ref SVGFEBlendElement.
 */
struct FEBlendComponent {
  /// Blend mode values.
  using Mode = MixBlendMode;

  Mode mode = Mode::Normal;  ///< Blend mode.

  /**
   * Parse a `mode` attribute value.
   *
   * @param value Attribute value.
   * @return The blend mode, or the initial value `normal` if \p value is not one of the keywords.
   */
  static Mode ModeFromAttribute(std::string_view value);
};

/**
 * Active SMIL animation overrides for \ref SVGFEBlendElement (`mode`).
 */
struct AnimatedFEBlendComponent {
  std::optional<MixBlendMode> mode;  ///< Animated `mode` override, if active.

  /// Return \p base overlaid with the active overrides.
  FEBlendComponent applyTo(FEBlendComponent base) const {
    OverlayAnimatedValue(base.mode, mode);
    return base;
  }
};

/**
 * Parameters for \ref SVGFEDropShadowElement.
 */
struct FEDropShadowComponent {
  double dx = 2.0;             ///< Horizontal offset.
  double dy = 2.0;             ///< Vertical offset.
  double stdDeviationX = 2.0;  ///< Blur standard deviation in X.
  double stdDeviationY = 2.0;  ///< Blur standard deviation in Y.

  /// The flood fill color, defaults to black.
  Property<css::Color> floodColor{"flood-color", []() -> std::optional<css::Color> {
                                    return css::Color(css::RGBA(0, 0, 0, 0xFF));
                                  }};

  /// The flood fill opacity, defaults to 1.
  Property<double> floodOpacity{"flood-opacity", []() -> std::optional<double> { return 1.0; }};
};

/**
 * Active SMIL animation overrides for \ref SVGFEDropShadowElement (`dx`, `dy`, `stdDeviation`).
 */
struct AnimatedFEDropShadowComponent {
  std::optional<double> dx;              ///< Animated `dx` override, if active.
  std::optional<double> dy;              ///< Animated `dy` override, if active.
  std::optional<Vector2d> stdDeviation;  ///< Animated `stdDeviation` override, if active.

  /// Return \p base overlaid with the active overrides.
  FEDropShadowComponent applyTo(FEDropShadowComponent base) const {
    OverlayAnimatedValue(base.dx, dx);
    OverlayAnimatedValue(base.dy, dy);
    OverlayAnimatedPair(base.stdDeviationX, base.stdDeviationY, stdDeviation);
    return base;
  }
};

/**
 * Marker component for \ref SVGFEComponentTransferElement.
 *
 * The element itself has no parameters; its children (feFuncR/G/B/A) define the transfer
 * functions for each channel.
 */
struct FEComponentTransferComponent {
  int placeholder = 0;  ///< Placeholder to avoid empty struct issues with entt.
};

/**
 * Parameters for a feFuncR/G/B/A child element within feComponentTransfer.
 *
 * Each func element defines a transfer function for one RGBA channel.
 */
struct FEFuncComponent {
  /// Which channel this function applies to.
  enum class Channel : std::uint8_t { R, G, B, A };

  /// Transfer function type.
  enum class FuncType : std::uint8_t {
    Identity,  ///< No change.
    Table,     ///< Piecewise linear lookup.
    Discrete,  ///< Step function lookup.
    Linear,    ///< slope * C + intercept.
    Gamma,     ///< amplitude * pow(C, exponent) + offset.
  };

  Channel channel;                     ///< Which channel this applies to.
  FuncType type = FuncType::Identity;  ///< Transfer function type.
  std::vector<double> tableValues;     ///< Values for table/discrete types.
  double slope = 1.0;                  ///< Slope for linear type.
  double intercept = 0.0;              ///< Intercept for linear type.
  double amplitude = 1.0;              ///< Amplitude for gamma type.
  double exponent = 1.0;               ///< Exponent for gamma type.
  double offset = 0.0;                 ///< Offset for gamma type.

  /// Construct a \ref FEFuncComponent for the given channel.
  explicit FEFuncComponent(Channel ch) : channel(ch) {}
};

/**
 * Active SMIL animation overrides for a feFuncR/G/B/A element (`type`, `tableValues`, `slope`,
 * `intercept`, `amplitude`, `exponent`, `offset`).
 */
struct AnimatedFEFuncComponent {
  std::optional<FEFuncComponent::FuncType> type;   ///< Animated `type` override, if active.
  std::optional<std::vector<double>> tableValues;  ///< Animated `tableValues` override, if active.
  std::optional<double> slope;                     ///< Animated `slope` override, if active.
  std::optional<double> intercept;                 ///< Animated `intercept` override, if active.
  std::optional<double> amplitude;                 ///< Animated `amplitude` override, if active.
  std::optional<double> exponent;                  ///< Animated `exponent` override, if active.
  std::optional<double> offset;                    ///< Animated `offset` override, if active.

  /// Return \p base overlaid with the active overrides.
  FEFuncComponent applyTo(FEFuncComponent base) const {
    OverlayAnimatedValue(base.type, type);
    OverlayAnimatedValue(base.tableValues, tableValues);
    OverlayAnimatedValue(base.slope, slope);
    OverlayAnimatedValue(base.intercept, intercept);
    OverlayAnimatedValue(base.amplitude, amplitude);
    OverlayAnimatedValue(base.exponent, exponent);
    OverlayAnimatedValue(base.offset, offset);
    return base;
  }
};

/**
 * Parameters for \ref SVGFEConvolveMatrixElement.
 */
struct FEConvolveMatrixComponent {
  /// Edge mode for out-of-bounds pixels.
  enum class EdgeMode : std::uint8_t {
    Duplicate,  ///< Clamp to nearest edge pixel.
    Wrap,       ///< Wrap around (modular arithmetic).
    None,       ///< Treat as transparent black.
  };

  int orderX = 3;                           ///< Kernel width.
  int orderY = 3;                           ///< Kernel height.
  std::vector<double> kernelMatrix;         ///< Kernel values (orderX * orderY).
  std::optional<double> divisor;            ///< Divisor (nullopt = sum of kernel values).
  double bias = 0.0;                        ///< Bias added to result.
  std::optional<int> targetX;               ///< Target X (nullopt = floor(orderX/2)).
  std::optional<int> targetY;               ///< Target Y (nullopt = floor(orderY/2)).
  EdgeMode edgeMode = EdgeMode::Duplicate;  ///< Edge handling mode.
  bool preserveAlpha = false;               ///< If true, only filter RGB channels.
  /// True when `order` named a finite value above \ref kMaximumFilterConvolveOrder. The parser
  /// leaves \ref orderX and \ref orderY unchanged, and the filter fails closed.
  bool orderExceedsLimit = false;
};

/**
 * Active SMIL animation overrides for \ref SVGFEConvolveMatrixElement (`order`, `kernelMatrix`,
 * `divisor`, `bias`, `targetX`, `targetY`, `edgeMode`, `preserveAlpha`).
 */
struct AnimatedFEConvolveMatrixComponent {
  /// An animated kernel order together with its over-limit flag, which override as one value.
  struct Order {
    int x = 0;                  ///< Kernel width.
    int y = 0;                  ///< Kernel height.
    bool exceedsLimit = false;  ///< See \ref FEConvolveMatrixComponent::orderExceedsLimit.
  };

  std::optional<Order> order;  ///< Animated `order` override, if active.
  std::optional<std::vector<double>>
      kernelMatrix;               ///< Animated `kernelMatrix` override, if active.
  std::optional<double> divisor;  ///< Animated `divisor` override, if active.
  std::optional<double> bias;     ///< Animated `bias` override, if active.
  std::optional<int> targetX;     ///< Animated `targetX` override, if active.
  std::optional<int> targetY;     ///< Animated `targetY` override, if active.
  std::optional<FEConvolveMatrixComponent::EdgeMode>
      edgeMode;                       ///< Animated `edgeMode` override, if active.
  std::optional<bool> preserveAlpha;  ///< Animated `preserveAlpha` override, if active.

  /// Return \p base overlaid with the active overrides.
  FEConvolveMatrixComponent applyTo(FEConvolveMatrixComponent base) const {
    if (order) {
      base.orderX = order->x;
      base.orderY = order->y;
      base.orderExceedsLimit = order->exceedsLimit;
    }
    OverlayAnimatedValue(base.kernelMatrix, kernelMatrix);
    OverlayAnimatedValue(base.divisor, divisor);
    OverlayAnimatedValue(base.bias, bias);
    OverlayAnimatedValue(base.targetX, targetX);
    OverlayAnimatedValue(base.targetY, targetY);
    OverlayAnimatedValue(base.edgeMode, edgeMode);
    OverlayAnimatedValue(base.preserveAlpha, preserveAlpha);
    return base;
  }
};

/**
 * Parameters for \ref SVGFEMorphologyElement.
 */
struct FEMorphologyComponent {
  /// Morphology operator.
  enum class Operator : std::uint8_t {
    Erode,   ///< Per-channel minimum in the window.
    Dilate,  ///< Per-channel maximum in the window.
  };

  Operator op = Operator::Erode;  ///< Erode or dilate.
  double radiusX = 0.0;           ///< Horizontal radius.
  double radiusY = 0.0;           ///< Vertical radius.
};

/**
 * Active SMIL animation overrides for \ref SVGFEMorphologyElement (`operator`, `radius`).
 */
struct AnimatedFEMorphologyComponent {
  std::optional<FEMorphologyComponent::Operator> op;  ///< Animated `operator` override, if active.
  std::optional<Vector2d> radius;                     ///< Animated `radius` override, if active.

  /// Return \p base overlaid with the active overrides.
  FEMorphologyComponent applyTo(FEMorphologyComponent base) const {
    OverlayAnimatedValue(base.op, op);
    OverlayAnimatedPair(base.radiusX, base.radiusY, radius);
    return base;
  }
};

/**
 * Marker component for \ref SVGFETileElement.
 *
 * The feTile element has no element-specific parameters. It tiles its input's content
 * (within the input's primitive subregion) across its own primitive subregion.
 */
struct FETileComponent {
  int placeholder = 0;  ///< Placeholder to avoid empty struct issues with entt.
};

/**
 * Parameters for \ref SVGFEImageElement.
 */
struct FEImageComponent {
  RcString href;  ///< Image URL or fragment reference.
  PreserveAspectRatio preserveAspectRatio =
      PreserveAspectRatio::Default();  ///< How to fit the image.
};

/**
 * Parameters for \ref SVGFEDisplacementMapElement.
 */
struct FEDisplacementMapComponent {
  /// Channel selector.
  enum class Channel : std::uint8_t { R, G, B, A };

  double scale = 0.0;                     ///< Displacement scale factor.
  Channel xChannelSelector = Channel::A;  ///< Channel to use for X displacement.
  Channel yChannelSelector = Channel::A;  ///< Channel to use for Y displacement.
};

/**
 * Active SMIL animation overrides for \ref SVGFEDisplacementMapElement (`scale`,
 * `xChannelSelector`, `yChannelSelector`).
 */
struct AnimatedFEDisplacementMapComponent {
  std::optional<double> scale;  ///< Animated `scale` override, if active.
  std::optional<FEDisplacementMapComponent::Channel>
      xChannelSelector;  ///< Animated `xChannelSelector` override, if active.
  std::optional<FEDisplacementMapComponent::Channel>
      yChannelSelector;  ///< Animated `yChannelSelector` override, if active.

  /// Return \p base overlaid with the active overrides.
  FEDisplacementMapComponent applyTo(FEDisplacementMapComponent base) const {
    OverlayAnimatedValue(base.scale, scale);
    OverlayAnimatedValue(base.xChannelSelector, xChannelSelector);
    OverlayAnimatedValue(base.yChannelSelector, yChannelSelector);
    return base;
  }
};

/**
 * Parameters for \ref SVGFETurbulenceElement.
 */
struct FETurbulenceComponent {
  /// Noise type.
  enum class Type : std::uint8_t {
    FractalNoise,  ///< Fractal Brownian motion.
    Turbulence,    ///< Turbulence (absolute value noise).
  };

  Type type = Type::Turbulence;  ///< Noise type.
  double baseFrequencyX = 0.0;   ///< Base frequency X.
  double baseFrequencyY = 0.0;   ///< Base frequency Y.
  int numOctaves = 1;            ///< Number of octaves.
  double seed = 0.0;             ///< Random seed.
  bool stitchTiles = false;      ///< Whether to stitch tiles.
};

/**
 * Active SMIL animation overrides for \ref SVGFETurbulenceElement (`type`, `baseFrequency`,
 * `numOctaves`, `seed`, `stitchTiles`).
 */
struct AnimatedFETurbulenceComponent {
  std::optional<FETurbulenceComponent::Type> type;  ///< Animated `type` override, if active.
  std::optional<Vector2d> baseFrequency;  ///< Animated `baseFrequency` override, if active.
  std::optional<int> numOctaves;          ///< Animated `numOctaves` override, if active.
  std::optional<double> seed;             ///< Animated `seed` override, if active.
  std::optional<bool> stitchTiles;        ///< Animated `stitchTiles` override, if active.

  /// Return \p base overlaid with the active overrides.
  FETurbulenceComponent applyTo(FETurbulenceComponent base) const {
    OverlayAnimatedValue(base.type, type);
    OverlayAnimatedPair(base.baseFrequencyX, base.baseFrequencyY, baseFrequency);
    OverlayAnimatedValue(base.numOctaves, numOctaves);
    OverlayAnimatedValue(base.seed, seed);
    OverlayAnimatedValue(base.stitchTiles, stitchTiles);
    return base;
  }
};

/**
 * Marker component for \ref SVGFEMergeElement.
 *
 * The merge element itself has no parameters; its children (feMergeNode) specify the inputs.
 */
struct FEMergeComponent {
  int placeholder = 0;  ///< Placeholder to avoid empty struct issues with entt.
};

/**
 * Parameters for a feMergeNode child element within feMerge.
 *
 * Each merge node specifies an input via the `in` attribute. The inputs are composited
 * bottom-to-top using Source Over.
 */
struct FEMergeNodeComponent {
  /// The input to this merge node. Parsed from the `in` attribute.
  std::optional<FilterInput> in;
};

/**
 * Active SMIL animation overrides for \ref SVGFEMergeNodeElement (`in`).
 */
struct AnimatedFEMergeNodeComponent {
  std::optional<FilterInput> in;  ///< Animated `in` override, if active.

  /// Return \p base overlaid with the active overrides.
  FEMergeNodeComponent applyTo(FEMergeNodeComponent base) const {
    OverlayAnimatedValue(base.in, in);
    return base;
  }
};

/**
 * Light source parameters, stored on feDistantLight, fePointLight, or feSpotLight child elements.
 */
struct LightSourceComponent {
  /// Light source type.
  enum class Type : std::uint8_t { Distant, Point, Spot };

  Type type;  ///< Which kind of light source is represented.

  // feDistantLight attributes.
  double azimuth = 0.0;    ///< Angle in the XY plane (degrees).
  double elevation = 0.0;  ///< Angle above the XY plane (degrees).

  // fePointLight / feSpotLight attributes.
  double x = 0.0;  ///< X position.
  double y = 0.0;  ///< Y position.
  double z = 0.0;  ///< Z position.

  // feSpotLight attributes.
  double pointsAtX = 0.0;                   ///< X target.
  double pointsAtY = 0.0;                   ///< Y target.
  double pointsAtZ = 0.0;                   ///< Z target.
  double spotExponent = 1.0;                ///< Spotlight exponent (falloff).
  std::optional<double> limitingConeAngle;  ///< Cone angle limit (degrees).

  /// Construct a \ref LightSourceComponent for the given light type.
  explicit LightSourceComponent(Type t) : type(t) {}
};

/**
 * Active SMIL animation overrides for a light source element (`azimuth`, `elevation`, `x`, `y`,
 * `z`, `pointsAtX`, `pointsAtY`, `pointsAtZ`, `specularExponent`, `limitingConeAngle`).
 */
struct AnimatedLightSourceComponent {
  std::optional<double> azimuth;            ///< Animated `azimuth` override, if active.
  std::optional<double> elevation;          ///< Animated `elevation` override, if active.
  std::optional<double> x;                  ///< Animated `x` override, if active.
  std::optional<double> y;                  ///< Animated `y` override, if active.
  std::optional<double> z;                  ///< Animated `z` override, if active.
  std::optional<double> pointsAtX;          ///< Animated `pointsAtX` override, if active.
  std::optional<double> pointsAtY;          ///< Animated `pointsAtY` override, if active.
  std::optional<double> pointsAtZ;          ///< Animated `pointsAtZ` override, if active.
  std::optional<double> spotExponent;       ///< Animated `specularExponent` override, if active.
  std::optional<double> limitingConeAngle;  ///< Animated `limitingConeAngle` override, if active.

  /// Return \p base overlaid with the active overrides.
  LightSourceComponent applyTo(LightSourceComponent base) const {
    OverlayAnimatedValue(base.azimuth, azimuth);
    OverlayAnimatedValue(base.elevation, elevation);
    OverlayAnimatedValue(base.x, x);
    OverlayAnimatedValue(base.y, y);
    OverlayAnimatedValue(base.z, z);
    OverlayAnimatedValue(base.pointsAtX, pointsAtX);
    OverlayAnimatedValue(base.pointsAtY, pointsAtY);
    OverlayAnimatedValue(base.pointsAtZ, pointsAtZ);
    OverlayAnimatedValue(base.spotExponent, spotExponent);
    OverlayAnimatedValue(base.limitingConeAngle, limitingConeAngle);
    return base;
  }
};

/**
 * Parameters for \ref SVGFEDiffuseLightingElement.
 */
struct FEDiffuseLightingComponent {
  double surfaceScale = 1.0;     ///< Height of surface when alpha=1.
  double diffuseConstant = 1.0;  ///< Diffuse reflection constant (kd).

  /// `lighting-color` property, specifying the color of the light source (default: white).
  Property<css::Color> lightingColor{"lighting-color", []() -> std::optional<css::Color> {
                                       return css::Color(css::RGBA(0xFF, 0xFF, 0xFF, 0xFF));
                                     }};
};

/**
 * Active SMIL animation overrides for \ref SVGFEDiffuseLightingElement (`surfaceScale`,
 * `diffuseConstant`).
 */
struct AnimatedFEDiffuseLightingComponent {
  std::optional<double> surfaceScale;     ///< Animated `surfaceScale` override, if active.
  std::optional<double> diffuseConstant;  ///< Animated `diffuseConstant` override, if active.

  /// Return \p base overlaid with the active overrides.
  FEDiffuseLightingComponent applyTo(FEDiffuseLightingComponent base) const {
    OverlayAnimatedValue(base.surfaceScale, surfaceScale);
    OverlayAnimatedValue(base.diffuseConstant, diffuseConstant);
    return base;
  }
};

/**
 * Parameters for \ref SVGFESpecularLightingElement.
 */
struct FESpecularLightingComponent {
  double surfaceScale = 1.0;      ///< Height of surface when alpha=1.
  double specularConstant = 1.0;  ///< Specular reflection constant (ks).
  double specularExponent = 1.0;  ///< Specular exponent (1..128).

  /// `lighting-color` property, specifying the color of the light source (default: white).
  Property<css::Color> lightingColor{"lighting-color", []() -> std::optional<css::Color> {
                                       return css::Color(css::RGBA(0xFF, 0xFF, 0xFF, 0xFF));
                                     }};
};

/**
 * Active SMIL animation overrides for \ref SVGFESpecularLightingElement (`surfaceScale`,
 * `specularConstant`, `specularExponent`).
 */
struct AnimatedFESpecularLightingComponent {
  std::optional<double> surfaceScale;      ///< Animated `surfaceScale` override, if active.
  std::optional<double> specularConstant;  ///< Animated `specularConstant` override, if active.
  std::optional<double> specularExponent;  ///< Animated `specularExponent` override, if active.

  /// Return \p base overlaid with the active overrides.
  FESpecularLightingComponent applyTo(FESpecularLightingComponent base) const {
    OverlayAnimatedValue(base.surfaceScale, surfaceScale);
    OverlayAnimatedValue(base.specularConstant, specularConstant);
    OverlayAnimatedValue(base.specularExponent, specularExponent);
    return base;
  }
};

/// Every component that holds active overrides of a filter primitive's parameters.
using AnimatedFilterPrimitiveParameters = entt::type_list<
    AnimatedFilterPrimitiveComponent, AnimatedFEGaussianBlurComponent, AnimatedFEOffsetComponent,
    AnimatedFECompositeComponent, AnimatedFEColorMatrixComponent, AnimatedFEBlendComponent,
    AnimatedFEDropShadowComponent, AnimatedFEFuncComponent, AnimatedFEConvolveMatrixComponent,
    AnimatedFEMorphologyComponent, AnimatedFEDisplacementMapComponent,
    AnimatedFETurbulenceComponent, AnimatedFEMergeNodeComponent, AnimatedLightSourceComponent,
    AnimatedFEDiffuseLightingComponent, AnimatedFESpecularLightingComponent>;

/// @cond INTERNAL
// Forward declare for presentation attribute parsing helpers.
ParseResult<bool> ParseFeFloodPresentationAttribute(EntityHandle handle, std::string_view name,
                                                    const parser::PropertyParseFnParams& params);
ParseResult<bool> ParseFeDropShadowPresentationAttribute(
    EntityHandle handle, std::string_view name, const parser::PropertyParseFnParams& params);
ParseResult<bool> ParseFeDiffuseLightingPresentationAttribute(
    EntityHandle handle, std::string_view name, const parser::PropertyParseFnParams& params);
ParseResult<bool> ParseFeSpecularLightingPresentationAttribute(
    EntityHandle handle, std::string_view name, const parser::PropertyParseFnParams& params);
/// @endcond

}  // namespace donner::svg::components
