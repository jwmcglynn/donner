#pragma once
/// @file

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <utility>
#include <variant>
#include <vector>

#include "donner/base/MathUtils.h"
#include "donner/base/RcString.h"
#include "donner/base/SmallVector.h"
#include "donner/base/Transform.h"
#include "donner/svg/components/animation/AnimationValueSampler.h"
#include "donner/svg/components/filter/FilterGraph.h"

namespace donner::svg {

/// Clamp a finite nonnegative radius to the filter-work bound. @param value Requested pixels.
inline double BoundedPositiveFilterPixels(double value) {
  if (!std::isfinite(value) || value <= 0.0) {
    return 0.0;
  }
  return std::min(value, static_cast<double>(components::kMaximumFilterPixelRadius));
}

/// Clamp a finite offset to the filter-work bound. @param value Requested pixels.
inline double BoundedSignedFilterPixels(double value) {
  if (!std::isfinite(value)) {
    return 0.0;
  }
  return std::clamp(value, -static_cast<double>(components::kMaximumFilterPixelOffset),
                    static_cast<double>(components::kMaximumFilterPixelOffset));
}

/**
 * Clamp a device offset to the filter-work bound, treating an offset within a millionth of a pixel
 * of a whole pixel as that whole pixel: unit conversions leave such residue on offsets authored as
 * whole pixels, and resampling by it would only soften their edges.
 *
 * @param value Requested pixels.
 */
inline double BoundedFilterOffsetPixels(double value) {
  constexpr double kWholePixelTolerance = 1e-6;
  const double bounded = BoundedSignedFilterPixels(value);
  const double whole = std::round(bounded);
  return std::abs(bounded - whole) < kWholePixelTolerance ? whole : bounded;
}

/// The number of inputs a primitive reads through the filter attribute surface. feComposite,
/// feBlend and feDisplacementMap each take a second input (`in2`); feMerge is variadic and reads
/// exactly the list it was built with, and every other primitive reads at most one input. The cap
/// of two is deliberate rather than a lower bound: those primitives never sample a third input, so
/// an extra entry a caller appends must not widen the node's subregion either.
inline size_t FilterInputSlotCount(const components::FilterNode& node) {
  using namespace components;
  if (std::holds_alternative<filter_primitive::Composite>(node.primitive) ||
      std::holds_alternative<filter_primitive::Blend>(node.primitive) ||
      std::holds_alternative<filter_primitive::DisplacementMap>(node.primitive)) {
    return 2;
  }
  return node.inputs.size();
}

/// The input in slot @p index, or the default for a slot the graph left empty. A slot the graph
/// never populated is an unspecified `in`/`in2` attribute, and both resolve the same way: to the
/// preceding primitive's result, which is SourceGraphic only when this node is the first
/// primitive in the filter. Falling back to the node's own first input instead would silently
/// composite, blend, or displace a buffer against itself.
inline components::FilterInput FilterInputOrDefault(const components::FilterNode& node,
                                                    size_t index) {
  return index < node.inputs.size() ? node.inputs[index] : components::FilterInput{};
}

/// Device scale of the filter X axis. @param transform Filter-to-device transform.
inline double FilterDeviceScaleX(const Transform2d& transform) {
  return std::max(transform.transformVector(Vector2d(1.0, 0.0)).length(), 1e-12);
}

/// Device scale of the filter Y axis. @param transform Transform. @param scaleX X-axis scale.
inline double FilterDeviceScaleY(const Transform2d& transform, double scaleX) {
  return NearZero(scaleX, 1e-12) ? std::abs(transform.data[3])
                                 : std::max(std::abs(transform.determinant()) / scaleX, 1e-12);
}

/// Effective device-pixel scale of the filter X and Y axes. @param transform Transform.
inline Vector2d FilterDeviceScale(const Transform2d& transform) {
  const double scaleX = FilterDeviceScaleX(transform);
  return Vector2d(scaleX, FilterDeviceScaleY(transform, scaleX));
}

/// Resolve an effect length in device pixels.
/// @param value Length. @param bound Object extent. @param scale Device scale.
/// @param objectBounds Whether unitless lengths use object-bounding-box units.
inline double FilterLengthInPixels(double value, double bound, double scale, bool objectBounds) {
  return std::abs(objectBounds ? value * bound : value) * scale;
}

/// 2x2 linear mapping from normalized channel deltas `(XC - 0.5, YC - 0.5)` in the primitive
/// coordinate system to device-pixel displacement `(dx, dy)`.
struct DisplacementScaleMatrix {
  double xx = 0.0;  ///< Device x displacement per unit x-channel delta.
  double xy = 0.0;  ///< Device x displacement per unit y-channel delta.
  double yx = 0.0;  ///< Device y displacement per unit x-channel delta.
  double yy = 0.0;  ///< Device y displacement per unit y-channel delta.
};

/// Resolve a filter offset vector in device coordinates.
/// @param offset User offset. @param bounds Object extents. @param objectBounds Unit mode.
/// @param transform Filter-to-device transform.
inline Vector2d FilterOffsetInPixels(Vector2d offset, Vector2d bounds, bool objectBounds,
                                     const Transform2d& transform) {
  const Vector2d userOffset =
      objectBounds ? Vector2d(offset.x * bounds.x, offset.y * bounds.y) : offset;
  return transform.transformVector(userOffset);
}

/**
 * Resolve an feDisplacementMap `scale` into a 2x2 device-pixel displacement matrix.
 *
 * Filter Effects 1 defines `scale` in the primitive coordinate system, so the authored displacement
 * vector `(scaleU * (XC - 0.5), scaleV * (YC - 0.5))` transforms through the linear part of
 * \p transform as a whole (preserving anisotropic axis scaling, rotation, and skew).
 *
 * @param scale Authored scale.
 * @param bounds Object extents, used in object-bounding-box units.
 * @param objectBounds Whether the primitive units are object-bounding-box units.
 * @param transform Filter-to-device transform.
 */
inline DisplacementScaleMatrix DisplacementScaleInPixels(double scale, Vector2d bounds,
                                                         bool objectBounds,
                                                         const Transform2d& transform) {
  const Vector2d xAxis =
      FilterOffsetInPixels(Vector2d(scale, 0.0), bounds, objectBounds, transform);
  const Vector2d yAxis =
      FilterOffsetInPixels(Vector2d(0.0, scale), bounds, objectBounds, transform);
  return DisplacementScaleMatrix{
      .xx = BoundedSignedFilterPixels(xAxis.x),
      .xy = BoundedSignedFilterPixels(yAxis.x),
      .yx = BoundedSignedFilterPixels(xAxis.y),
      .yy = BoundedSignedFilterPixels(yAxis.y),
  };
}

/// Input a filter layer's capture must include beyond each output pixel, in device pixels.
struct FilterInputMargin {
  Vector2d pixels;                   ///< Farthest input read from an output pixel, per axis.
  std::optional<Box2d> userCapture;  ///< User-space rectangle the capture must cover in full.
  Vector2d captureReach;     ///< Input read beyond \ref userCapture by the primitives feeding it.
  bool wholeRegion = false;  ///< Some primitive can read any position in its input.
};

/// Accumulates each primitive's input reach in device pixels, converting lengths with the same
/// helpers and bounds the filter executors use. Each primitive's reach rounds up to whole pixels
/// before the chain adds them: morphology radii round to the nearest pixel, blur kernels round up,
/// and a fractional offset reads the whole pixels on both sides of its shift.
///
/// Blur-family graphs under rotation or skew may instead run on the transformed path's local
/// raster, scaled by each filter axis's length, where blurs and offsets read whole local pixels
/// before the result maps back to the device. Their reach is the larger of the two.
struct FilterInputMarginBuilder {
  Transform2d deviceFromFilter;  ///< Filter user space to raster pixels.
  Vector2d scale;                ///< Device scale of each filter axis.
  Vector2d localScale;           ///< Scale of the transformed path's local raster.
  Vector2d bounds;               ///< Element bounding box size, or 1 without one.
  bool objectBounds = false;     ///< Whether primitive lengths are bounding-box fractions.
  FilterInputMargin margin;      ///< Accumulated margin.

  /// Device length of a nonnegative primitive length. @param value Length. @param axis 0 or 1.
  double length(double value, int axis) const {
    return value >= 0 ? BoundedPositiveFilterPixels(
                            FilterLengthInPixels(value, axis == 0 ? bounds.x : bounds.y,
                                                 axis == 0 ? scale.x : scale.y, objectBounds))
                      : 0.0;
  }

  /// Round a reach up to whole pixels. @param pixels Reach per axis.
  static Vector2d wholePixels(Vector2d pixels) {
    return Vector2d(std::ceil(pixels.x), std::ceil(pixels.y));
  }

  /// Device footprint of a reach measured in pixels along each filter axis. Under rotation or
  /// skew, the transformed blur path samples along the filter axes, which land on slanted device
  /// directions: each device axis gets the absolute linear coefficients times the user-space
  /// reach. Primitives that execute on the device raster read along the device axes instead, so
  /// the footprint keeps at least the per-axis reach.
  /// @param axisPixels Reach in pixels along the filter X and Y axes.
  Vector2d footprint(Vector2d axisPixels) const {
    const double* m = deviceFromFilter.data;
    const double userX = axisPixels.x / scale.x;
    const double userY = axisPixels.y / scale.y;
    // A slanted reach can exceed the per-axis radius bound; the raster layout bounds it later.
    const double limit = static_cast<double>(components::kMaximumFilterSurfaceDimension);
    const auto device = [&](double reach, double axisReach) {
      return std::isfinite(reach) ? std::clamp(reach, axisReach, std::max(axisReach, limit))
                                  : limit;
    };
    return Vector2d(device(std::abs(m[0]) * userX + std::abs(m[2]) * userY, axisPixels.x),
                    device(std::abs(m[1]) * userX + std::abs(m[3]) * userY, axisPixels.y));
  }

  /// Device extent of a primitive offset. @param dx X offset. @param dy Y offset.
  Vector2d offset(double dx, double dy) const {
    const Vector2d pixels = FilterOffsetInPixels({dx, dy}, bounds, objectBounds, deviceFromFilter);
    return Vector2d(std::abs(BoundedSignedFilterPixels(pixels.x)),
                    std::abs(BoundedSignedFilterPixels(pixels.y)));
  }

  /// User-space value of a primitive length or offset. @param value Value. @param axis 0 or 1.
  double user(double value, int axis) const {
    return objectBounds ? value * (axis == 0 ? bounds.x : bounds.y) : value;
  }

  /// Device extent of local raster pixels, mapped through the filter's linear part.
  /// @param localPixels Signed local raster pixels along each filter axis.
  Vector2d localToDevice(Vector2d localPixels) const {
    const Vector2d device = deviceFromFilter.transformVector(
        Vector2d(localPixels.x / localScale.x, localPixels.y / localScale.y));
    return Vector2d(std::abs(device.x), std::abs(device.y));
  }

  /// Reach of an offset: a fractional offset blends the whole pixels on either side of it, so on
  /// the device raster the reach rounds up to whole pixels, and on the local raster it is the
  /// farthest of the whole local pixels around the offset, mapped back. @param dx X offset.
  /// @param dy Y offset.
  Vector2d offsetReach(double dx, double dy) const {
    const auto pixelsAround = [](double value) {
      const double bounded = BoundedFilterOffsetPixels(value);
      return std::array<double, 2>{std::floor(bounded), std::ceil(bounded)};
    };
    Vector2d reach = wholePixels(offset(dx, dy));
    for (const double x : pixelsAround(user(dx, 0) * localScale.x)) {
      for (const double y : pixelsAround(user(dy, 1) * localScale.y)) {
        const Vector2d local = localToDevice(Vector2d(x, y));
        reach = Vector2d(std::max(reach.x, local.x), std::max(reach.y, local.y));
      }
    }
    return reach;
  }

  /// Reach of a blur: three standard deviations, rounded up to whole pixels on the device raster
  /// or on the local raster. @param stdDeviationX X deviation. @param stdDeviationY Y deviation.
  Vector2d blurReach(double stdDeviationX, double stdDeviationY) const {
    const Vector2d device = footprint(
        wholePixels(Vector2d(3.0 * length(stdDeviationX, 0), 3.0 * length(stdDeviationY, 1))));
    const auto localRadius = [&](double deviation, int axis) {
      return deviation >= 0
                 ? std::ceil(BoundedPositiveFilterPixels(3.0 * user(deviation, axis) *
                                                         (axis == 0 ? localScale.x : localScale.y)))
                 : 0.0;
    };
    const Vector2d local = localToDevice(Vector2d(localRadius(stdDeviationX, 0), 0.0)) +
                           localToDevice(Vector2d(0.0, localRadius(stdDeviationY, 1)));
    return Vector2d(std::max(device.x, local.x), std::max(device.y, local.y));
  }

  /// Wrapping edges read the opposite side of the input, which may lie anywhere in the region.
  void add(const components::filter_primitive::GaussianBlur& blur) {
    if (blur.edgeMode == components::filter_primitive::GaussianBlur::EdgeMode::Wrap) {
      margin.wholeRegion = true;
      return;
    }
    margin.pixels += blurReach(blur.stdDeviationX, blur.stdDeviationY);
  }

  void add(const components::filter_primitive::DropShadow& shadow) {
    margin.pixels +=
        offsetReach(shadow.dx, shadow.dy) + blurReach(shadow.stdDeviationX, shadow.stdDeviationY);
  }

  void add(const components::filter_primitive::Offset& value) {
    margin.pixels += offsetReach(value.dx, value.dy);
  }

  void add(const components::filter_primitive::Morphology& morphology) {
    margin.pixels += footprint(
        wholePixels(Vector2d(length(morphology.radiusX, 0), length(morphology.radiusY, 1))));
  }

  /// A map channel lies in [0, 1], so each normalized delta lies in [-0.5, 0.5] and the per-axis
  /// displacement reach is half the L1 norm of that row of the displacement matrix. Both backends
  /// sample bilinearly, reading one pixel past the rounded-down displaced position.
  void add(const components::filter_primitive::DisplacementMap& displacement) {
    const DisplacementScaleMatrix matrix =
        DisplacementScaleInPixels(displacement.scale, bounds, objectBounds, deviceFromFilter);
    const double halfX = 0.5 * (std::abs(matrix.xx) + std::abs(matrix.xy));
    const double halfY = 0.5 * (std::abs(matrix.yx) + std::abs(matrix.yy));
    margin.pixels += Vector2d(std::ceil(halfX) + 1.0, std::ceil(halfY) + 1.0);
  }

  /// Wrapping edges read the opposite side of the input, which may lie anywhere in the region.
  void add(const components::filter_primitive::ConvolveMatrix& convolve) {
    if (convolve.edgeMode == components::filter_primitive::ConvolveMatrix::EdgeMode::Wrap) {
      margin.wholeRegion = true;
      return;
    }
    const int maxOrder = components::kMaximumFilterConvolveOrder;
    const double orderX = static_cast<double>(std::clamp(convolve.orderX, 0, maxOrder));
    const double orderY = static_cast<double>(std::clamp(convolve.orderY, 0, maxOrder));
    double reachX = orderX;
    double reachY = orderY;
    if (convolve.kernelUnitLength.has_value() && convolve.kernelUnitLength->x > 0.0 &&
        convolve.kernelUnitLength->y > 0.0) {
      const double stepX = std::clamp(length(convolve.kernelUnitLength->x, 0), 0.0,
                                      static_cast<double>(components::kMaximumFilterPixelOffset));
      const double stepY = std::clamp(length(convolve.kernelUnitLength->y, 1), 0.0,
                                      static_cast<double>(components::kMaximumFilterPixelOffset));
      reachX = std::ceil(orderX * stepX) + 1.0;
      reachY = std::ceil(orderY * stepY) + 1.0;
    }
    margin.pixels += footprint(Vector2d(reachX, reachY));
  }

  /// Surface normals read the neighboring pixels.
  void add(const components::filter_primitive::DiffuseLighting&) {
    margin.pixels += footprint(Vector2d(1.0, 1.0));
  }

  /// Surface normals read the neighboring pixels.
  void add(const components::filter_primitive::SpecularLighting&) {
    margin.pixels += footprint(Vector2d(1.0, 1.0));
  }

  /// Point-wise primitives read only the input pixel under each output pixel.
  template <typename T>
  void add(const T&) {}

  /// feTile repeats its input's subregion, so the capture must cover that whole rectangle. It is
  /// known here only when the input primitive authors its region in user-space units; otherwise
  /// the tile may read anywhere in the filter region.
  void addTile(const components::FilterNode* input) {
    const auto userLength = [](const std::optional<Lengthd>& value) {
      return value.has_value() &&
             (value->unit == Lengthd::Unit::Px || value->unit == Lengthd::Unit::None);
    };
    if (input == nullptr || objectBounds || input->hasAnimatedRegion() || !userLength(input->x) ||
        !userLength(input->y) || !userLength(input->width) || !userLength(input->height)) {
      margin.wholeRegion = true;
      return;
    }
    const Box2d source = Box2d::FromXYWH(input->x->value, input->y->value, input->width->value,
                                         input->height->value);
    margin.userCapture = margin.userCapture ? Box2d::Union(*margin.userCapture, source) : source;
    // The primitives before the tile read past its source subregion.
    margin.captureReach = Vector2d(std::max(margin.captureReach.x, margin.pixels.x),
                                   std::max(margin.captureReach.y, margin.pixels.y));
  }
};

/// Index of the closest node before \p index whose `result` is \p name, the node a reference to
/// that name resolves to, or `std::nullopt` when no earlier node defines it.
/// @param graph Filter graph. @param index The reading node. @param name The referenced name.
inline std::optional<size_t> PrecedingResultIndex(const components::FilterGraph& graph,
                                                  size_t index, const RcString& name) {
  for (size_t prior = index; prior-- > 0;) {
    if (graph.nodes[prior].result.has_value() && *graph.nodes[prior].result == name) {
      return prior;
    }
  }
  return std::nullopt;
}

/// The node a primitive's first input names, or `nullptr` when it reads a standard input.
inline const components::FilterNode* FilterFirstInputNode(const components::FilterGraph& graph,
                                                          size_t index) {
  using namespace components;
  const FilterInput input = FilterInputOrDefault(graph.nodes[index], 0);
  if (const auto* name = std::get_if<FilterInput::Named>(&input.value)) {
    if (const std::optional<size_t> prior = PrecedingResultIndex(graph, index, name->name)) {
      return &graph.nodes[*prior];
    }
  }
  if (std::holds_alternative<FilterStandardInput>(input.value) || index == 0) {
    return nullptr;
  }
  return &graph.nodes[index - 1];
}

/// Device pixels per filter user unit along each axis.
/// @param deviceFromFilter Filter user space to device pixels.
inline Vector2d FilterDeviceAxisScale(const Transform2d& deviceFromFilter) {
  return Vector2d(deviceFromFilter.transformVector(Vector2d(1.0, 0.0)).length(),
                  deviceFromFilter.transformVector(Vector2d(0.0, 1.0)).length());
}

/// Scale of the transformed path's local raster, clamped to at least one pixel per user unit.
/// @param deviceFromFilter Filter user space to device pixels.
inline Vector2d TransformedPathLocalScale(const Transform2d& deviceFromFilter) {
  const Vector2d deviceScale = FilterDeviceAxisScale(deviceFromFilter);
  return Vector2d(std::max(1.0, deviceScale.x), std::max(1.0, deviceScale.y));
}

/// Whether \p node is a Gaussian blur or drop shadow. @param node Filter node.
inline bool IsBlurFilterNode(const components::FilterNode& node) {
  return std::holds_alternative<components::filter_primitive::GaussianBlur>(node.primitive) ||
         std::holds_alternative<components::filter_primitive::DropShadow>(node.primitive);
}

/// Whether \p node depends only on captured source pixels or results in its graph.
/// @param node Filter primitive.
inline bool OnlyCapturedFilterInputs(const components::FilterNode& node) {
  using namespace components;
  return std::none_of(node.inputs.begin(), node.inputs.end(), [](const FilterInput& input) {
    const auto* standard = std::get_if<FilterStandardInput>(&input.value);
    return standard && *standard != FilterStandardInput::SourceGraphic &&
           *standard != FilterStandardInput::SourceAlpha;
  });
}

/// Whether \p node may run on the transformed path's local raster: a blur, drop shadow, offset or
/// merge without a primitive subregion whose standard inputs are SourceGraphic or SourceAlpha. Any
/// named input is admitted, including forward or missing references, which the same executor
/// resolves as it does on the device raster. @param node Filter node.
inline bool IsTransformedBlurPathNode(const components::FilterNode& node) {
  using namespace components;
  const bool admitted = IsBlurFilterNode(node) ||
                        std::holds_alternative<filter_primitive::Offset>(node.primitive) ||
                        std::holds_alternative<filter_primitive::Merge>(node.primitive);
  if (!admitted || node.hasExplicitRegion() || node.hasAnimatedRegion()) {
    return false;
  }
  return OnlyCapturedFilterInputs(node);
}

/// The minimum Gaussian deviation along each filter axis that can cover the local raster's
/// resampling footprint in device pixels.
inline constexpr double kMinimumBlurringDeviationPixels = 1.0;

/// Whether \p node is a Gaussian blur meeting \ref kMinimumBlurringDeviationPixels on both axes.
/// @param node Filter node. @param deviceScale Device pixels per user unit along each axis.
inline bool IsBlurringNode(const components::FilterNode& node, const Vector2d& deviceScale) {
  const auto* blur = std::get_if<components::filter_primitive::GaussianBlur>(&node.primitive);
  return blur != nullptr &&
         blur->stdDeviationX * deviceScale.x >= kMinimumBlurringDeviationPixels &&
         blur->stdDeviationY * deviceScale.y >= kMinimumBlurringDeviationPixels;
}

/// Whether input \p input of node \p index carries only blurred content, given \p blurred for the
/// nodes before it: a standard input, an unresolved name or a forward reference does not.
/// @param graph Filter graph. @param blurred Per-node results so far. @param input The input.
/// @param index The reading node.
inline bool FilterInputIsBlurred(const components::FilterGraph& graph,
                                 const std::vector<bool>& blurred,
                                 const components::FilterInput& input, size_t index) {
  using namespace components;
  if (std::holds_alternative<FilterInput::Previous>(input.value)) {
    return index > 0 && blurred[index - 1];
  }
  const auto* name = std::get_if<FilterInput::Named>(&input.value);
  const std::optional<size_t> prior =
      name != nullptr ? PrecedingResultIndex(graph, index, name->name) : std::nullopt;
  return prior.has_value() && blurred[*prior];
}

/// Whether \p node fills the shadow color or masks a flood with blurred alpha.
/// @param node Filter primitive.
inline bool IsShadowColorNode(const components::FilterNode& node) {
  using namespace components;
  using namespace filter_primitive;
  if (node.hasExplicitRegion() || node.hasAnimatedRegion() || !OnlyCapturedFilterInputs(node)) {
    return false;
  }
  const auto* composite = std::get_if<Composite>(&node.primitive);
  return std::holds_alternative<Flood>(node.primitive) ||
         (composite && composite->op == Composite::Operator::In);
}

/// Whether the color input of an In composite is a flood and its mask was blurred.
/// @param graph Filter graph. @param blurred Per-node results so far. @param index Composite node.
inline bool IsBlurredShadowColor(const components::FilterGraph& graph,
                                 const std::vector<bool>& blurred, size_t index) {
  using namespace components;
  const FilterNode& node = graph.nodes[index];
  const auto* composite = std::get_if<filter_primitive::Composite>(&node.primitive);
  if (!composite || composite->op != filter_primitive::Composite::Operator::In) {
    return false;
  }
  const FilterInput color = FilterInputOrDefault(node, 0);
  std::optional<size_t> colorIndex;
  if (const auto* name = std::get_if<FilterInput::Named>(&color.value)) {
    colorIndex = PrecedingResultIndex(graph, index, name->name);
  } else if (index > 0 && std::holds_alternative<FilterInput::Previous>(color.value)) {
    colorIndex = index - 1;
  }
  return colorIndex &&
         std::holds_alternative<filter_primitive::Flood>(graph.nodes[*colorIndex].primitive) &&
         FilterInputIsBlurred(graph, blurred, FilterInputOrDefault(node, 1), index);
}

/// Input slots contributing to a blur analysis. A shadow split leaves its foreground off-raster.
/// @param node Filter primitive. @param omitForeground Whether to skip a final merge slot.
inline size_t BlurPathInputCount(const components::FilterNode& node, bool omitForeground) {
  if (!std::holds_alternative<components::filter_primitive::Merge>(node.primitive)) {
    return std::max<size_t>(FilterInputSlotCount(node), 1);
  }
  return node.inputs.size() - static_cast<size_t>(omitForeground && !node.inputs.empty());
}

/**
 * Whether every path from SourceGraphic or SourceAlpha to the output of \p graph passes through a
 * Gaussian blur (\ref IsBlurringNode). Content that reaches the output unblurred, such as the
 * SourceGraphic node of a shadow merge, would be resampled onto the local raster and back,
 * softening its edges. A merge reads exactly its inputs, so an empty merge carries nothing
 * unblurred; every other node reads its first input slot, the previous result when unset.
 *
 * @param graph Filter graph.
 * @param deviceScale Device pixels per user unit along each axis.
 * @param splitShadow Ignore the last merge input and permit a flood masked by blurred alpha.
 */
inline bool FilterOutputIsBlurred(const components::FilterGraph& graph, const Vector2d& deviceScale,
                                  bool splitShadow = false) {
  std::vector<bool> blurred(graph.nodes.size(), false);
  for (size_t index = 0; index < graph.nodes.size(); ++index) {
    const components::FilterNode& node = graph.nodes[index];
    if (std::holds_alternative<components::filter_primitive::Flood>(node.primitive)) {
      // A generator does not inherit the previous node's blur.
      continue;
    }
    const size_t slots = BlurPathInputCount(node, splitShadow && index + 1 == graph.nodes.size());
    bool all = true;
    for (size_t slot = 0; slot < slots; ++slot) {
      all = all && FilterInputIsBlurred(graph, blurred, FilterInputOrDefault(node, slot), index);
    }
    blurred[index] = IsBlurringNode(node, deviceScale) || all ||
                     (splitShadow && IsBlurredShadowColor(graph, blurred, index));
  }
  return !blurred.empty() && blurred.back();
}

/// Whether \p graph is a chain of blurs, drop shadows and offsets in which each node reads only
/// the previous result, the first reading SourceGraphic, with no named results.
/// @param graph Filter graph.
inline bool IsLinearBlurChain(const components::FilterGraph& graph) {
  using namespace components;
  return std::all_of(graph.nodes.begin(), graph.nodes.end(), [](const FilterNode& node) {
    const bool linearInput =
        node.inputs.empty() ||
        (node.inputs.size() == 1 &&
         (std::holds_alternative<FilterInput::Previous>(node.inputs[0].value) ||
          node.inputs[0].value == FilterInput::Type(FilterStandardInput::SourceGraphic)));
    return linearInput && !node.result.has_value() &&
           !std::holds_alternative<filter_primitive::Merge>(node.primitive);
  });
}

/**
 * Whether \p graph may run on the transformed path's local raster, whose axes are the filter's
 * user axes scaled to device resolution, so a blur keeps its user-space shape under rotation or
 * skew. Eligible graphs use user-space primitive units and are built only from nodes
 * \ref IsTransformedBlurPathNode admits. A linear chain of blurs, drop shadows and offsets with at
 * least one blur is eligible (\ref IsLinearBlurChain); a graph with merges, named results or
 * SourceAlpha is eligible only when it blurs everything it outputs (\ref FilterOutputIsBlurred).
 *
 * @param graph Filter graph.
 * @param deviceFromFilter Filter user space to device pixels.
 */
inline bool IsEligibleForTransformedBlurPath(const components::FilterGraph& graph,
                                             const Transform2d& deviceFromFilter) {
  if (graph.nodes.empty() || graph.primitiveUnits == PrimitiveUnits::ObjectBoundingBox ||
      !std::all_of(graph.nodes.begin(), graph.nodes.end(), IsTransformedBlurPathNode)) {
    return false;
  }
  return (IsLinearBlurChain(graph) &&
          std::any_of(graph.nodes.begin(), graph.nodes.end(), IsBlurFilterNode)) ||
         FilterOutputIsBlurred(graph, FilterDeviceAxisScale(deviceFromFilter));
}

/// Whether any blur or drop shadow of \p graph has unequal X and Y deviations. @param graph Graph.
inline bool GraphHasAnisotropicBlur(const components::FilterGraph& graph) {
  using namespace components;
  const auto anisotropic = [](const auto& blur) {
    return !NearEquals(blur.stdDeviationX, blur.stdDeviationY, 1e-6);
  };
  for (const FilterNode& node : graph.nodes) {
    if (const auto* blur = std::get_if<filter_primitive::GaussianBlur>(&node.primitive);
        blur && anisotropic(*blur)) {
      return true;
    }
    if (const auto* shadow = std::get_if<filter_primitive::DropShadow>(&node.primitive);
        shadow && anisotropic(*shadow)) {
      return true;
    }
  }
  return false;
}

/**
 * Whether an eligible graph must use the local raster: always under skew, and under rotation when
 * a blur is anisotropic, since a device-axis blur cannot reproduce either shape.
 *
 * @param graph Filter graph.
 * @param deviceFromFilter Filter user space to device pixels.
 */
inline bool ShouldUseTransformedBlurPath(const components::FilterGraph& graph,
                                         const Transform2d& deviceFromFilter) {
  const Vector2d xAxis = deviceFromFilter.transformVector(Vector2d(1.0, 0.0));
  const Vector2d yAxis = deviceFromFilter.transformVector(Vector2d(0.0, 1.0));
  if (!NearZero(xAxis.x * yAxis.x + xAxis.y * yAxis.y, 1e-6)) {
    return true;
  }
  const bool hasRotation =
      !NearZero(deviceFromFilter.data[1], 1e-6) || !NearZero(deviceFromFilter.data[2], 1e-6);
  return hasRotation && GraphHasAnisotropicBlur(graph);
}

/// Return the standard source preserved as a sharp foreground, when \p input selects one.
/// @param input Filter input.
inline std::optional<components::FilterStandardInput> SharpShadowSource(
    const components::FilterInput& input) {
  using components::FilterStandardInput;
  const auto* standard = std::get_if<FilterStandardInput>(&input.value);
  if (standard && (*standard == FilterStandardInput::SourceGraphic ||
                   *standard == FilterStandardInput::SourceAlpha)) {
    return *standard;
  }
  return std::nullopt;
}

/// Return the sharp layer above the blurred input layers of a shadow merge.
/// @param graph Filter graph with a final node. @param deviceScale Device pixels per filter unit.
inline std::optional<components::FilterStandardInput> ShadowMergeForeground(
    const components::FilterGraph& graph, const Vector2d& deviceScale) {
  const auto& last = graph.nodes.back();
  if (!std::holds_alternative<components::filter_primitive::Merge>(last.primitive) ||
      last.inputs.size() < 2) {
    return std::nullopt;
  }
  const auto foreground = SharpShadowSource(last.inputs.back());
  if (!foreground ||
      !std::all_of(graph.nodes.begin(), graph.nodes.end(),
                   [](const auto& node) {
                     return IsTransformedBlurPathNode(node) || IsShadowColorNode(node);
                   }) ||
      !FilterOutputIsBlurred(graph, deviceScale, /*splitShadow=*/true)) {
    return std::nullopt;
  }
  return foreground;
}

/// Identify the sharp foreground of a transformed drop shadow or shadow merge.
/// @param graph Filter graph. @param deviceFromFilter Filter user space to device pixels.
inline std::optional<components::FilterStandardInput> TransformedShadowForeground(
    const components::FilterGraph& graph, const Transform2d& deviceFromFilter) {
  using namespace components;
  if (graph.nodes.empty() || graph.primitiveUnits == PrimitiveUnits::ObjectBoundingBox) {
    return std::nullopt;
  }
  const FilterNode& last = graph.nodes.back();
  if (last.hasExplicitRegion() || last.hasAnimatedRegion()) {
    return std::nullopt;
  }
  if (graph.nodes.size() == 1 &&
      std::holds_alternative<filter_primitive::DropShadow>(last.primitive)) {
    const FilterInput input = FilterInputOrDefault(last, 0);
    if (std::holds_alternative<FilterInput::Previous>(input.value)) {
      return FilterStandardInput::SourceGraphic;
    }
    return SharpShadowSource(input);
  }
  return ShadowMergeForeground(graph, FilterDeviceAxisScale(deviceFromFilter));
}

/// Return the sharp foreground when the transformed split can use the ordinary device fallback.
/// @param graph Filter graph. @param deviceFromFilter Filter user space to device pixels.
/// @param deviceFallbackFits Whether the device graph also fits the execution budget.
inline std::optional<components::FilterStandardInput> ApplicableTransformedShadow(
    const components::FilterGraph& graph, const Transform2d& deviceFromFilter,
    bool deviceFallbackFits) {
  if (!deviceFallbackFits || !ShouldUseTransformedBlurPath(graph, deviceFromFilter)) {
    return std::nullopt;
  }
  return TransformedShadowForeground(graph, deviceFromFilter);
}

/// The shadow executed on the filter-aligned raster and its merge with the untouched capture.
struct TransformedShadowGraphs {
  components::FilterGraph shadow;
  components::FilterGraph merge;
  bool preservePaddedBlur = false;  ///< Internal stages of an explicit feDropShadow.
};

/// Split an eligible shadow into two graphs. BackgroundImage in the merge is the projected
/// shadow texture supplied by the renderer, independent of the document's backdrop.
/// @param graph Filter graph. @param foreground Sharp input from \ref TransformedShadowForeground.
inline TransformedShadowGraphs SplitTransformedShadow(const components::FilterGraph& graph,
                                                      components::FilterStandardInput foreground) {
  using namespace components;
  using namespace filter_primitive;
  const FilterNode& last = graph.nodes.back();
  const auto colorSpace = last.colorInterpolationFilters.value_or(graph.colorInterpolationFilters);
  TransformedShadowGraphs split{graph, graph};
  split.merge.colorInterpolationFilters = colorSpace;
  split.merge.nodes = {FilterNode{
      .primitive = Merge{},
      .inputs = {FilterInput(FilterStandardInput::BackgroundImage), FilterInput(foreground)}}};
  if (const auto* drop = std::get_if<DropShadow>(&last.primitive)) {
    split.preservePaddedBlur = true;
    const RcString alpha("shadow-alpha");
    split.shadow.colorInterpolationFilters = colorSpace;
    split.shadow.nodes = {
        FilterNode{.primitive = GaussianBlur{drop->stdDeviationX, drop->stdDeviationY},
                   .inputs = {FilterInput(FilterStandardInput::SourceAlpha)}},
        FilterNode{.primitive = Offset{drop->dx, drop->dy}, .result = alpha},
        FilterNode{.primitive = Flood{drop->floodColor, drop->floodOpacity}},
        FilterNode{.primitive = Composite{Composite::Operator::In},
                   .inputs = {FilterInput(FilterInput::Previous{}),
                              FilterInput(FilterInput::Named{alpha})}},
    };
  } else {
    split.shadow.nodes.back().inputs.pop_back();
  }
  return split;
}

/**
 * Whether a filter runs on the transformed path's local raster, the one decision both renderers
 * share. It needs a nonempty filter region and an invertible transform. An eligible graph then runs
 * there when the transform requires it (\ref ShouldUseTransformedBlurPath). When its full
 * execution does not fit the device raster's budget, a linear blur chain also runs there at any
 * transform rather than being refused; graphs with merges or named results are not admitted to
 * that fallback.
 *
 * @param graph Filter graph.
 * @param filterRegion Filter region in user space.
 * @param deviceFromFilter Filter user space to device pixels.
 * @param fullExecutionFits Whether the graph fits the execution budget on the device raster.
 */
inline bool UsesTransformedBlurPath(const components::FilterGraph& graph,
                                    const std::optional<Box2d>& filterRegion,
                                    const Transform2d& deviceFromFilter, bool fullExecutionFits) {
  if (!filterRegion.has_value() || filterRegion->width() <= 0.0 || filterRegion->height() <= 0.0 ||
      NearZero(deviceFromFilter.determinant(), 1e-12)) {
    return false;
  }
  const bool useLocal = ShouldUseTransformedBlurPath(graph, deviceFromFilter);
  if (useLocal && fullExecutionFits && TransformedShadowForeground(graph, deviceFromFilter)) {
    return true;
  }
  return IsEligibleForTransformedBlurPath(graph, deviceFromFilter) &&
         (useLocal || (!fullExecutionFits && IsLinearBlurChain(graph)));
}

/// Map device pixels onto the filter-aligned raster, including its input padding.
inline Transform2d FilterRasterFromDevice(const Transform2d& deviceFromFilter,
                                          Vector2d paddedOrigin, Vector2d scale) {
  return deviceFromFilter.inverse() * Transform2d::Translate(-paddedOrigin) *
         Transform2d::Scale(scale.x, scale.y);
}

/// Whether the already-admitted local raster can receive SourceGraphic directly. Only wholly
/// blurred outputs use this path, because a sharp branch still needs device coverage.
inline bool CanCaptureFilterSourceLocally(const components::FilterGraph& graph,
                                          const Transform2d& deviceFromFilter) {
  return graph.canCaptureSourceInFilterSpace && !graph.keepsViewportAlignedCapture &&
         FilterOutputIsBlurred(graph, FilterDeviceAxisScale(deviceFromFilter));
}

/// User-space padding of the local raster: 3 sigma + 1 for the largest blur deviation.
/// @param graph Filter graph.
inline double ComputeTransformedBlurPadding(const components::FilterGraph& graph) {
  using namespace components;
  double maxSigma = 0.0;
  for (const FilterNode& node : graph.nodes) {
    if (const auto* blur = std::get_if<filter_primitive::GaussianBlur>(&node.primitive)) {
      maxSigma = std::max({maxSigma, blur->stdDeviationX, blur->stdDeviationY});
    } else if (const auto* shadow = std::get_if<filter_primitive::DropShadow>(&node.primitive)) {
      maxSigma = std::max({maxSigma, shadow->stdDeviationX, shadow->stdDeviationY});
    }
  }
  return maxSigma * 3.0 + 1.0;
}

/// Finish a device reach: one more pixel covers rounding at the reach's edge.
/// @param reach Accumulated device reach per axis.
inline Vector2d FinishFilterReach(Vector2d reach) {
  return reach.x > 0.0 || reach.y > 0.0 ? reach + Vector2d(1.0, 1.0) : reach;
}

/// Conservatively measure how far beyond each output pixel a filter graph reads its raster. Every
/// primitive counts, including those fed only by generators: feFlood, feImage and feTurbulence
/// produce output only over the raster, so a later blur or tile still needs the raster to extend
/// past the viewport. Reaches add up, since chained primitives compound.
/// @param graph Filter graph. @param deviceFromFilter Filter user space to raster pixels.
inline FilterInputMargin ComputeFilterSamplingReach(const components::FilterGraph& graph,
                                                    const Transform2d& deviceFromFilter) {
  const bool objectBounds = graph.primitiveUnits == PrimitiveUnits::ObjectBoundingBox &&
                            graph.elementBoundingBox.has_value();
  const double scaleX = FilterDeviceScaleX(deviceFromFilter);
  const Vector2d localScale = TransformedPathLocalScale(deviceFromFilter);
  FilterInputMarginBuilder builder{
      deviceFromFilter, Vector2d(scaleX, FilterDeviceScaleY(deviceFromFilter, scaleX)),
      localScale,       objectBounds ? graph.elementBoundingBox->size() : Vector2d(1.0, 1.0),
      objectBounds,     {}};
  for (size_t index = 0; index < graph.nodes.size(); ++index) {
    if (std::holds_alternative<components::filter_primitive::Tile>(graph.nodes[index].primitive)) {
      builder.addTile(FilterFirstInputNode(graph, index));
      continue;
    }
    std::visit([&](const auto& primitive) { builder.add(primitive); },
               graph.nodes[index].primitive);
  }
  FilterInputMargin margin = builder.margin;
  margin.pixels = FinishFilterReach(margin.pixels);
  margin.captureReach = FinishFilterReach(margin.captureReach);
  return margin;
}

/// The input margin a filter layer's capture gets: the graph's sampling reach, or none when the
/// capture must stay viewport-aligned (see
/// \ref components::FilterGraph::keepsViewportAlignedCapture and feTurbulence).
/// @param graph Filter graph. @param deviceFromFilter Filter user space to raster pixels.
inline FilterInputMargin ComputeFilterInputMargin(const components::FilterGraph& graph,
                                                  const Transform2d& deviceFromFilter) {
  if (graph.keepsViewportAlignedCapture || components::FilterGraphHasTurbulence(graph)) {
    return {};
  }
  return ComputeFilterSamplingReach(graph, deviceFromFilter);
}

/// Filter input raster layout relative to a viewport. Raster texel (0, 0) lies at viewport pixel
/// (-\ref offsetX, -\ref offsetY).
struct FilterInputBuffer {
  int width = 0;    ///< Raster width in pixels.
  int height = 0;   ///< Raster height in pixels.
  int offsetX = 0;  ///< Raster pixels left of the viewport; negative when it starts inside it.
  int offsetY = 0;  ///< Raster pixels above the viewport; negative when it starts inside it.

  /// Whether the raster extends past the viewport on any side.
  [[nodiscard]] bool exceedsViewport(int viewportWidth, int viewportHeight) const {
    return offsetX != 0 || offsetY != 0 || width != viewportWidth || height != viewportHeight;
  }
};

/// One axis of a \ref FilterInputBuffer.
struct FilterInputAxis {
  int before = 0;  ///< Pixels before the viewport.
  int extent = 0;  ///< Total pixels.
};

/// Pixels to extend a filter input raster past one viewport edge.
/// @param beyond How far the filter region extends past the edge.
/// @param needed Input the graph reads past that edge.
inline int FilterInputExtension(double beyond, double needed) {
  if (!(beyond > 0.0) || !(needed > 0.0)) {
    return 0;
  }
  const double limit = static_cast<double>(components::kMaximumFilterSurfaceDimension);
  return static_cast<int>(std::ceil(std::min({beyond, needed, limit})));
}

/// Lay out one raster axis.
/// @param region Filter region extent on the axis, in device pixels.
/// @param reach Input read past an output pixel. @param capture Input rectangle to cover.
/// @param viewport Viewport extent on the axis.
inline FilterInputAxis LayoutFilterInputAxis(std::pair<double, double> region, double reach,
                                             std::optional<std::pair<double, double>> capture,
                                             int viewport) {
  const double viewportEnd = static_cast<double>(viewport);
  const double neededBefore = std::max(reach, capture ? -capture->first : 0.0);
  const double neededAfter = std::max(reach, capture ? capture->second - viewportEnd : 0.0);
  const int room = std::max(0, components::kMaximumFilterSurfaceDimension - viewport);
  FilterInputAxis axis;
  axis.before = std::min(FilterInputExtension(-region.first, neededBefore), room);
  const int after =
      std::min(FilterInputExtension(region.second - viewportEnd, neededAfter), room - axis.before);
  axis.extent = viewport + axis.before + after;
  return axis;
}

/// Lay out the input raster for a filter layer over a \p viewportWidth by \p viewportHeight
/// surface. Primitives that read input away from the output position need the filtered content
/// just past the viewport, so the raster extends by the graph's input margin wherever the filter
/// region extends past the viewport, up to the whole region for a graph with unbounded reach. Each
/// axis stays within the surface dimension limit; a layout over the pixel limit falls back to the
/// viewport. Renderers also fall back to the viewport when the larger raster would not fit the
/// frame's filter budgets.
inline FilterInputBuffer ComputeFilterInputBuffer(const components::FilterGraph& graph,
                                                  const std::optional<Box2d>& filterRegion,
                                                  const Transform2d& deviceFromFilter,
                                                  int viewportWidth, int viewportHeight) {
  const FilterInputBuffer viewport{viewportWidth, viewportHeight, 0, 0};
  if (!filterRegion.has_value()) {
    return viewport;
  }
  const FilterInputMargin margin = ComputeFilterInputMargin(graph, deviceFromFilter);
  const double limit = static_cast<double>(components::kMaximumFilterSurfaceDimension);
  const Vector2d reach = margin.wholeRegion ? Vector2d(limit, limit) : margin.pixels;
  const Box2d region = deviceFromFilter.transformBox(*filterRegion);
  std::optional<Box2d> capture;
  if (margin.userCapture) {
    const Box2d source = deviceFromFilter.transformBox(*margin.userCapture);
    capture = Box2d(source.topLeft - margin.captureReach, source.bottomRight + margin.captureReach);
  }
  const auto captureAxis = [&](int axis) -> std::optional<std::pair<double, double>> {
    if (!capture) {
      return std::nullopt;
    }
    return axis == 0 ? std::pair(capture->topLeft.x, capture->bottomRight.x)
                     : std::pair(capture->topLeft.y, capture->bottomRight.y);
  };
  const FilterInputAxis x = LayoutFilterInputAxis({region.topLeft.x, region.bottomRight.x}, reach.x,
                                                  captureAxis(0), viewportWidth);
  const FilterInputAxis y = LayoutFilterInputAxis({region.topLeft.y, region.bottomRight.y}, reach.y,
                                                  captureAxis(1), viewportHeight);
  const FilterInputBuffer result{x.extent, y.extent, x.before, y.before};
  const std::uint64_t pixels = static_cast<std::uint64_t>(std::max(result.width, 0)) *
                               static_cast<std::uint64_t>(std::max(result.height, 0));
  return pixels > components::kMaximumFilterSurfacePixels ? viewport : result;
}

/// Raster dimensions of a region-bounded layout round up to this many pixels, so a region that
/// moves by a fraction of a pixel, or regions of nearby sizes, keep one texture size.
inline constexpr int kFilterInputBufferGranularity = 64;

/// Whether a primitive of \p graph extends its input at the raster edge, duplicating or wrapping
/// edge pixels, so the raster must end exactly where its content does.
inline bool FilterGraphReadsRasterEdges(const components::FilterGraph& graph) {
  using namespace components::filter_primitive;
  return std::any_of(graph.nodes.begin(), graph.nodes.end(), [](const components::FilterNode& n) {
    if (const auto* blur = std::get_if<GaussianBlur>(&n.primitive)) {
      return blur->edgeMode != GaussianBlur::EdgeMode::None;
    }
    if (const auto* convolve = std::get_if<ConvolveMatrix>(&n.primitive)) {
      return convolve->edgeMode != ConvolveMatrix::EdgeMode::None;
    }
    return false;
  });
}

/// Whether every coordinate of \p box is finite.
inline bool IsFiniteBox(const Box2d& box) {
  return std::isfinite(box.topLeft.x) && std::isfinite(box.topLeft.y) &&
         std::isfinite(box.bottomRight.x) && std::isfinite(box.bottomRight.y);
}

/// The first device pixel index whose center lies at or beyond the continuous \p edge.
///
/// The filter region keeps a pixel of the filter's output when the pixel's center lies inside the
/// half-open region rectangle, the rule the per-pixel test applies under a rotating transform, so
/// an axis-aligned region keeps pixels `[FirstPixelCenterAtOrBeyond(left),
/// FirstPixelCenterAtOrBeyond(right))` along each axis. Axis-aligned primitive subregions instead
/// keep every pixel they touch; under a rotating transform both renderers test pixel centers.
inline double FirstPixelCenterAtOrBeyond(double edge) {
  return std::ceil(edge - 0.5);
}

/// The overlap of \p a and \p b, or `std::nullopt` when they share no area.
inline std::optional<Box2d> IntersectFilterBoxes(const Box2d& a, const Box2d& b) {
  const Vector2d topLeft(std::max(a.topLeft.x, b.topLeft.x), std::max(a.topLeft.y, b.topLeft.y));
  const Vector2d bottomRight(std::min(a.bottomRight.x, b.bottomRight.x),
                             std::min(a.bottomRight.y, b.bottomRight.y));
  if (!(topLeft.x < bottomRight.x) || !(topLeft.y < bottomRight.y)) {
    return std::nullopt;
  }
  return Box2d(topLeft, bottomRight);
}

/// Device pixels a filter layer's input must cover for the \p visible part of its device
/// \p region: the visible part expanded by the graph's reach, or the whole region for a graph that
/// can read anywhere, plus any tile source, clipped back to the region.
inline std::optional<Box2d> FilterInputRasterBox(const FilterInputMargin& margin,
                                                 const Box2d& region, const Box2d& visible,
                                                 const Transform2d& deviceFromFilter) {
  Box2d needed = margin.wholeRegion
                     ? region
                     : Box2d(visible.topLeft - margin.pixels, visible.bottomRight + margin.pixels);
  if (margin.userCapture) {
    const Box2d source = deviceFromFilter.transformBox(*margin.userCapture);
    needed = Box2d::Union(needed, Box2d(source.topLeft - margin.captureReach,
                                        source.bottomRight + margin.captureReach));
  }
  return IntersectFilterBoxes(needed, region);
}

/// The pixel-aligned raster over \p box, its size rounded up to \p granularity unless
/// \p exactEdges (or `granularity <= 1`), or `std::nullopt` past the surface limits.
inline std::optional<FilterInputBuffer> PixelAlignedFilterRaster(
    const Box2d& box, bool exactEdges, int granularity = kFilterInputBufferGranularity) {
  const auto extent = [&](double from, double to) {
    const double pixels = std::ceil(to) - std::floor(from);
    return (exactEdges || granularity <= 1) ? pixels
                                            : std::ceil(pixels / granularity) * granularity;
  };
  const double left = std::floor(box.topLeft.x);
  const double top = std::floor(box.topLeft.y);
  const double width = extent(box.topLeft.x, box.bottomRight.x);
  const double height = extent(box.topLeft.y, box.bottomRight.y);
  const double limit = static_cast<double>(components::kMaximumFilterSurfaceDimension);
  const double coordinateLimit = static_cast<double>(std::numeric_limits<int>::max() / 2);
  if (width > limit || height > limit || std::abs(left) > coordinateLimit ||
      std::abs(top) > coordinateLimit ||
      width * height > static_cast<double>(components::kMaximumFilterSurfacePixels)) {
    return std::nullopt;
  }
  return FilterInputBuffer{static_cast<int>(width), static_cast<int>(height),
                           static_cast<int>(-left), static_cast<int>(-top)};
}

/**
 * Lay out the input raster for a filter layer over only the part of its filter region that can
 * affect what a \p viewportWidth by \p viewportHeight surface shows.
 *
 * Output is visible only where the filter region meets the viewport, and each output pixel reads
 * input up to the graph's reach away, so the raster covers that visible part of the region
 * expanded by the reach, clipped back to the region since the capture holds nothing outside it. A
 * graph that can read anywhere in its input covers its whole region, and a tile source rectangle
 * is always covered. Dimensions round up to \ref kFilterInputBufferGranularity unless a primitive
 * reads the raster edge (\ref FilterGraphReadsRasterEdges). A region that shows nothing gets a
 * single-pixel raster.
 *
 * Graphs whose capture must stay aligned with the viewport (such as feTurbulence), a missing
 * region, and a layout past the surface limits use \ref ComputeFilterInputBuffer instead.
 */
inline FilterInputBuffer ComputeRegionFilterInputBuffer(
    const components::FilterGraph& graph, const std::optional<Box2d>& filterRegion,
    const Transform2d& deviceFromFilter, int viewportWidth, int viewportHeight,
    int granularity = kFilterInputBufferGranularity) {
  const auto viewportLayout = [&] {
    return ComputeFilterInputBuffer(graph, filterRegion, deviceFromFilter, viewportWidth,
                                    viewportHeight);
  };
  if (!filterRegion.has_value() || graph.keepsViewportAlignedCapture ||
      components::FilterGraphHasTurbulence(graph) || viewportWidth <= 0 || viewportHeight <= 0) {
    return viewportLayout();
  }
  const Box2d region = deviceFromFilter.transformBox(*filterRegion);
  if (!IsFiniteBox(region)) {
    return viewportLayout();
  }
  const std::optional<Box2d> visible = IntersectFilterBoxes(
      region, Box2d(Vector2d::Zero(), Vector2d(viewportWidth, viewportHeight)));
  const std::optional<Box2d> raster =
      visible ? FilterInputRasterBox(ComputeFilterInputMargin(graph, deviceFromFilter), region,
                                     *visible, deviceFromFilter)
              : std::nullopt;
  if (!raster.has_value()) {
    return FilterInputBuffer{1, 1, 0, 0};
  }
  const std::optional<FilterInputBuffer> layout =
      PixelAlignedFilterRaster(*raster, FilterGraphReadsRasterEdges(graph), granularity);
  return layout ? *layout : viewportLayout();
}

/// Whether a filter region shows nothing on a \p viewportWidth by \p viewportHeight surface: it
/// lies wholly outside it, so the layer's result is invisible and need not be captured or run.
/// @param filterRegion Filter region in filter user space.
/// @param deviceFromFilter Filter user space to surface pixels.
/// @param viewportWidth Surface width. @param viewportHeight Surface height.
inline bool FilterRegionShowsNothing(const Box2d& filterRegion, const Transform2d& deviceFromFilter,
                                     int viewportWidth, int viewportHeight) {
  const Box2d region = deviceFromFilter.transformBox(filterRegion);
  return IsFiniteBox(region) &&
         !IntersectFilterBoxes(region,
                               Box2d(Vector2d::Zero(), Vector2d(viewportWidth, viewportHeight)))
              .has_value();
}

/// Invert only finite, nonsingular transforms whose inverse remains finite.
/// @param deviceFromFilter Transform to validate.
inline std::optional<Transform2d> FiniteFilterInverse(const Transform2d& deviceFromFilter) {
  const auto finite = [](const Transform2d& destinationFromSource) {
    return std::all_of(std::begin(destinationFromSource.data), std::end(destinationFromSource.data),
                       [](double value) { return std::isfinite(value); });
  };
  const double determinant = deviceFromFilter.determinant();
  if (!finite(deviceFromFilter) || !std::isfinite(determinant) || NearZero(determinant, 1e-12)) {
    return std::nullopt;
  }
  const Transform2d filterFromDevice = deviceFromFilter.inverse();
  return finite(filterFromDevice) ? std::optional(filterFromDevice) : std::nullopt;
}

/// Resolved clipping bounds and optional un-clipped animated geometry, in user coordinates.
struct FilterRegionSample {
  Box2d bounds;                         ///< Clip region, intersected with the filter region.
  std::optional<Box2d> animatedRegion;  ///< Un-clipped region for image placement when sampled.
};

/** Per-invocation filter coordinates and subregion history, independent of GPU resources.
 * Construction snapshots coordinate metadata. The caller records each completed primitive's
 * subregion in execution order; no document handles or borrowed transforms are retained.
 */
struct FilterRegionContext {
  using FilterGraph = components::FilterGraph;  ///< Filter graph type.
  using FilterInput = components::FilterInput;  ///< Primitive input reference type.
  using FilterNode = components::FilterNode;    ///< Primitive node type.

  /// Build a coordinate snapshot for the actual source raster and referencing filter.
  /// @param graph Effective filter units and object bounds.
  /// @param sourceSize Source raster dimensions in pixels.
  /// @param filterRegion Filter region in user coordinates.
  /// @param deviceFromFilter Filter-to-device transform, copied into this context.
  /// @param primitiveBounds Optional backend-resolved percentage reference bounds.
  /// @param rasterRegion Raster-space clipping region when default history follows raster
  /// execution.
  FilterRegionContext(const FilterGraph& graph, Vector2i sourceSize, const Box2d& filterRegion,
                      const Transform2d& deviceFromFilter,
                      std::optional<Box2d> primitiveBounds = std::nullopt,
                      std::optional<Box2d> rasterRegion = std::nullopt)
      : filterRegion(filterRegion),
        deviceFromFilter(deviceFromFilter),
        scaleX(FilterDeviceScaleX(deviceFromFilter)),
        scaleY(FilterDeviceScaleY(deviceFromFilter, scaleX)),
        isObjectBoundingBox(graph.primitiveUnits == PrimitiveUnits::ObjectBoundingBox),
        boundingBoxWidth(graph.elementBoundingBox.has_value() ? graph.elementBoundingBox->width()
                                                              : 1.0),
        boundingBoxHeight(graph.elementBoundingBox.has_value() ? graph.elementBoundingBox->height()
                                                               : 1.0),
        boundingBoxX(graph.elementBoundingBox.has_value() ? graph.elementBoundingBox->topLeft.x
                                                          : 0.0),
        boundingBoxY(graph.elementBoundingBox.has_value() ? graph.elementBoundingBox->topLeft.y
                                                          : 0.0),
        primitiveUnitsBounds(primitiveBounds.value_or(
            computePrimitiveUnitsBounds(sourceSize, graph.primitiveViewport))),
        historyInDeviceSpace(rasterRegion.has_value()),
        historyFilterRegion(rasterRegion.value_or(filterRegion)),
        historySourceRegion(rasterRegion ? Box2d::FromXYWH(0, 0, sourceSize.x, sourceSize.y)
                                         : filterRegion),
        previousOutputSubregion(historySourceRegion) {
    const auto maybeFilterFromDevice = FiniteFilterInverse(deviceFromFilter);
    invertible = maybeFilterFromDevice.has_value();
    filterFromDevice = maybeFilterFromDevice.value_or(Transform2d());
  }

  /// Resolve an effect length along X. @param value Length in primitive units.
  double toPixelX(double value) const {
    return FilterLengthInPixels(value, boundingBoxWidth, scaleX, isObjectBoundingBox);
  }

  /// Resolve an effect length along Y. @param value Length in primitive units.
  double toPixelY(double value) const {
    return FilterLengthInPixels(value, boundingBoxHeight, scaleY, isObjectBoundingBox);
  }

  /// Resolve an offset vector. @param dx X offset. @param dy Y offset.
  Vector2d toPixelOffset(double dx, double dy) const {
    return FilterOffsetInPixels({dx, dy}, {boundingBoxWidth, boundingBoxHeight},
                                isObjectBoundingBox, deviceFromFilter);
  }

  /// Look up an input region, falling back to the previous output for missing names.
  /// @param input Input reference.
  Box2d resolveInputSubregion(const FilterInput& input) const {
    if (const auto* named = std::get_if<FilterInput::Named>(&input.value)) {
      // The latest recorded primitive with the name wins, as it does for the result itself.
      for (std::size_t index = namedSubregions_.size(); index-- > 0;) {
        if (namedSubregions_[index].result == named->name) {
          return namedSubregions_[index].bounds;
        }
      }
      return previousOutputSubregion;
    }
    if (const auto* standard = std::get_if<components::FilterStandardInput>(&input.value)) {
      if (*standard == components::FilterStandardInput::FillPaint) {
        return fillPaintRegion.value_or(historySourceRegion);
      }
      if (*standard == components::FilterStandardInput::StrokePaint) {
        return strokePaintRegion.value_or(historySourceRegion);
      }
      return historySourceRegion;
    }
    return previousOutputSubregion;
  }

  /// Resolve explicit or input-derived primitive bounds. @param node Primitive to evaluate.
  Box2d computeNodeSubregion(const FilterNode& node) const {
    if (!invertible) {
      return Box2d::CreateEmpty(Vector2d::Zero());
    }
    if (node.hasExplicitRegion()) {
      return explicitNodeSubregion(node);
    }
    const Box2d bounds = computeDefaultSubregion(node);
    if (historyInDeviceSpace && (bounds.width() <= 0 || bounds.height() <= 0)) {
      return Box2d::CreateEmpty(filterFromDevice.transformPosition(bounds.topLeft));
    }
    return historyInDeviceSpace ? filterFromDevice.transformBox(bounds) : bounds;
  }

  /// Evaluate admitted region stacks after the default subregion is known.
  /// @param node Primitive with immutable recipes. Its execution cost must already be admitted.
  FilterRegionSample sampleNodeSubregion(const FilterNode& node) const {
    if (!invertible) {
      return {Box2d::CreateEmpty(Vector2d::Zero()), std::nullopt};
    }
    const Box2d base =
        node.hasExplicitRegion() ? explicitNodeRegion(node) : computeNodeSubregion(node);
    if (!node.hasAnimatedRegion()) {
      return {computeNodeSubregion(node), std::nullopt};
    }
    const std::array<std::optional<Lengthd>, 4> authored = {node.x, node.y, node.width,
                                                            node.height};
    std::array<double, 4> values = {base.topLeft.x, base.topLeft.y, base.width(), base.height()};
    bool sampled = false;
    for (std::size_t i = 0; i < values.size(); ++i) {
      if (const auto result = sampleRegionField(
              node, i, authored[i].value_or(Lengthd(values[i], Lengthd::Unit::Px)))) {
        values[i] = *result;
        sampled = true;
      }
    }
    const Box2d region =
        Box2d::FromXYWH(values[0], values[1], std::max(0.0, values[2]), std::max(0.0, values[3]));
    return {intersect(region, filterRegion), sampled ? std::optional(region) : std::nullopt};
  }

  /// Retain a user-space primitive region for later input-derived defaults.
  /// @param node Completed primitive. @param bounds Region used for that primitive.
  void recordSubregion(const FilterNode& node, const Box2d& bounds) {
    storeSubregion(node, bounds);
  }

  /// Retain the raster executor's already-converted and bounded primitive region.
  /// @param node Completed primitive. @param bounds Explicit region, or absent for input defaults.
  void recordRasterSubregion(const FilterNode& node, std::optional<Box2d> bounds) {
    storeSubregion(
        node, bounds ? intersect(*bounds, historyFilterRegion) : computeDefaultSubregion(node));
  }

  /// Forget every recorded primitive region, as before a graph's first primitive.
  /// @param previous Region the first primitive's implicit input covers.
  void resetSubregionHistory(const Box2d& previous) {
    namedSubregions_.clear();
    previousOutputSubregion = previous;
  }

  /// Use admitted CPU paint-input coverage for standard-input default regions.
  /// @param fill FillPaint alpha bounds. @param stroke StrokePaint alpha bounds.
  void setPaintInputRegions(std::optional<Box2d> fill, std::optional<Box2d> stroke) {
    fillPaintRegion = fill;
    strokePaintRegion = stroke;
  }

  /// Resolve a position. @param length Value. @param extent Axis. @param origin Object origin.
  /// @param boundingBoxDimension Object extent on that axis. @param fontMetrics Element font
  /// metrics.
  double resolvePrimitivePosition(const Lengthd& length, Lengthd::Extent extent, double origin,
                                  double boundingBoxDimension,
                                  const FontMetrics& fontMetrics = FontMetrics()) const {
    return resolvePosition(length, extent, origin, boundingBoxDimension, fontMetrics);
  }

  /// Resolve a size. @param length Value. @param extent Axis. @param boundingBoxDimension Extent.
  /// @param fontMetrics Element font metrics.
  double resolvePrimitiveSize(const Lengthd& length, Lengthd::Extent extent,
                              double boundingBoxDimension,
                              const FontMetrics& fontMetrics = FontMetrics()) const {
    return resolveSize(length, extent, boundingBoxDimension, fontMetrics);
  }

  Box2d filterRegion;                 ///< Filter region in user coordinates.
  Transform2d deviceFromFilter;       ///< Filter-to-device transform.
  double scaleX = 1.0;                ///< Device scale along X derived from deviceFromFilter.
  double scaleY = 1.0;                ///< Device scale along Y derived from deviceFromFilter.
  bool isObjectBoundingBox = false;   ///< Whether primitiveUnits is objectBoundingBox.
  double boundingBoxWidth = 1.0;      ///< Element bounding box width, or 1 without one.
  double boundingBoxHeight = 1.0;     ///< Element bounding box height, or 1 without one.
  double boundingBoxX = 0.0;          ///< Element bounding box left edge, or 0 without one.
  double boundingBoxY = 0.0;          ///< Element bounding box top edge, or 0 without one.
  bool invertible = true;             ///< Whether deviceFromFilter has a finite inverse.
  Transform2d filterFromDevice;       ///< Finite inverse of deviceFromFilter, or identity if none.
  Box2d primitiveUnitsBounds;         ///< Reference bounds for percentage primitive lengths.
  bool historyInDeviceSpace = false;  ///< Whether subregion history is kept in raster space.
  Box2d historyFilterRegion;          ///< Region that clips default subregions, in history space.
  Box2d historySourceRegion;          ///< Subregion of the standard inputs, in history space.
  std::optional<Box2d> fillPaintRegion;    ///< FillPaint coverage bounds, when admitted.
  std::optional<Box2d> strokePaintRegion;  ///< StrokePaint coverage bounds, when admitted.
  Box2d previousOutputSubregion;           ///< Subregion of the most recently recorded primitive.

private:
  /// Region of one recorded primitive that has a result name.
  struct NamedSubregion {
    RcString result;  ///< The primitive's result name; copying it shares the characters.
    Box2d bounds;     ///< The region recorded for it.
  };

  void storeSubregion(const FilterNode& node, const Box2d& bounds) {
    previousOutputSubregion = bounds;
    if (node.result) {
      namedSubregions_.push_back(NamedSubregion{*node.result, bounds});
    }
  }

  /// Named primitives in recording order, one entry per record. A graph records each primitive
  /// once per execution and admission bounds it to kMaximumFilterGraphNodes primitives, so the
  /// entries fit the inline storage and a lookup compares at most that many names.
  SmallVector<NamedSubregion, components::kMaximumFilterGraphNodes> namedSubregions_;

  Box2d computeDefaultSubregion(const FilterNode& node) const {
    using namespace components;
    const bool sourceGenerator =
        std::holds_alternative<filter_primitive::Flood>(node.primitive) ||
        std::holds_alternative<filter_primitive::Turbulence>(node.primitive) ||
        std::holds_alternative<filter_primitive::Image>(node.primitive) ||
        std::holds_alternative<filter_primitive::Tile>(node.primitive);
    const size_t slots = FilterInputSlotCount(node);
    if (sourceGenerator || slots == 0) {
      return historyFilterRegion;
    }
    Box2d inputBounds = resolveInputSubregion(FilterInputOrDefault(node, 0));
    for (size_t index = 1; index < slots; ++index) {
      inputBounds =
          Box2d::Union(inputBounds, resolveInputSubregion(FilterInputOrDefault(node, index)));
    }
    expandPrimitiveBounds(node, inputBounds);
    return intersect(inputBounds, historyFilterRegion);
  }

  double contextOrigin(double origin) const { return isObjectBoundingBox ? origin : 0; }

  std::optional<double> sampleRegionField(const FilterNode& node, std::size_t index,
                                          Lengthd underlying) const {
    const auto& recipe = node.animatedRegion[index];
    if (!recipe) {
      return std::nullopt;
    }
    components::AnimationValueContext context;
    context.viewBox = primitiveUnitsBounds;
    context.fontMetrics = node.fontMetrics;
    context.extent = index % 2 == 0 ? Lengthd::Extent::X : Lengthd::Extent::Y;
    const double dimension = index % 2 == 0 ? boundingBoxWidth : boundingBoxHeight;
    const double origin = index % 2 == 0 ? boundingBoxX : boundingBoxY;
    context.mappedLengths = true;
    context.unitlessScale = isObjectBoundingBox ? dimension : 1;
    context.unitlessOrigin = index < 2 ? contextOrigin(origin) : 0;
    context.percentageOrigin = context.unitlessOrigin;
    const auto sampled = components::SampleContextualLengthRecipe(*recipe, underlying, context);
    if (!sampled) {
      return std::nullopt;
    }
    const double value =
        index < 2 ? resolvePosition(*sampled, context.extent, isObjectBoundingBox ? origin : 0,
                                    dimension, node.fontMetrics)
                  : resolveSize(*sampled, context.extent, dimension, node.fontMetrics);
    return std::isfinite(value) ? std::optional(value) : std::nullopt;
  }

  Box2d computePrimitiveUnitsBounds(Vector2i sourceSize,
                                    const std::optional<Box2d>& viewport) const {
    if (isObjectBoundingBox) {
      return Box2d::FromXYWH(boundingBoxX, boundingBoxY, boundingBoxWidth, boundingBoxHeight);
    }
    if (viewport) {
      return *viewport;
    }
    const double userWidth = NearZero(scaleX, 1e-12) ? static_cast<double>(sourceSize.x)
                                                     : static_cast<double>(sourceSize.x) / scaleX;
    const double userHeight = NearZero(scaleY, 1e-12) ? static_cast<double>(sourceSize.y)
                                                      : static_cast<double>(sourceSize.y) / scaleY;
    return Box2d::FromXYWH(0.0, 0.0, userWidth, userHeight);
  }

  double resolvePosition(const Lengthd& length, Lengthd::Extent extent, double origin,
                         double boundingBoxDimension, const FontMetrics& fontMetrics) const {
    if (isObjectBoundingBox && length.unit == Lengthd::Unit::None) {
      return origin + length.value * boundingBoxDimension;
    }
    if (length.unit == Lengthd::Unit::Percent) {
      const double referenceOrigin =
          isObjectBoundingBox ? (extent == Lengthd::Extent::X ? boundingBoxX : boundingBoxY) : 0.0;
      const double referenceSize =
          isObjectBoundingBox ? boundingBoxDimension
                              : (extent == Lengthd::Extent::X ? primitiveUnitsBounds.width()
                                                              : primitiveUnitsBounds.height());
      return referenceOrigin + referenceSize * length.value / 100.0;
    }
    return length.toPixels(primitiveUnitsBounds, fontMetrics, extent);
  }

  double resolveSize(const Lengthd& length, Lengthd::Extent extent, double boundingBoxDimension,
                     const FontMetrics& fontMetrics) const {
    if (isObjectBoundingBox && length.unit == Lengthd::Unit::None) {
      return length.value * boundingBoxDimension;
    }
    if (length.unit == Lengthd::Unit::Percent) {
      const double referenceSize =
          isObjectBoundingBox ? boundingBoxDimension
                              : (extent == Lengthd::Extent::X ? primitiveUnitsBounds.width()
                                                              : primitiveUnitsBounds.height());
      return referenceSize * length.value / 100.0;
    }
    return length.toPixels(primitiveUnitsBounds, fontMetrics, extent);
  }

  static Box2d intersect(const Box2d& first, const Box2d& second) {
    const Vector2d minimum(std::max(first.topLeft.x, second.topLeft.x),
                           std::max(first.topLeft.y, second.topLeft.y));
    const Vector2d maximum(
        std::max(minimum.x, std::min(first.bottomRight.x, second.bottomRight.x)),
        std::max(minimum.y, std::min(first.bottomRight.y, second.bottomRight.y)));
    return Box2d(minimum, maximum);
  }

  Box2d explicitNodeSubregion(const FilterNode& node) const {
    return intersect(explicitNodeRegion(node), filterRegion);
  }

  Box2d explicitNodeRegion(const FilterNode& node) const {
    const double x = node.x.has_value() ? resolvePosition(*node.x, Lengthd::Extent::X,
                                                          isObjectBoundingBox ? boundingBoxX : 0.0,
                                                          boundingBoxWidth, node.fontMetrics)
                                        : filterRegion.topLeft.x;
    const double y = node.y.has_value() ? resolvePosition(*node.y, Lengthd::Extent::Y,
                                                          isObjectBoundingBox ? boundingBoxY : 0.0,
                                                          boundingBoxHeight, node.fontMetrics)
                                        : filterRegion.topLeft.y;
    const double width = node.width.has_value() ? resolveSize(*node.width, Lengthd::Extent::X,
                                                              boundingBoxWidth, node.fontMetrics)
                                                : filterRegion.width();
    const double height = node.height.has_value() ? resolveSize(*node.height, Lengthd::Extent::Y,
                                                                boundingBoxHeight, node.fontMetrics)
                                                  : filterRegion.height();
    return Box2d(Vector2d(x, y), Vector2d(x + width, y + height));
  }

  Box2d expandByDeviceSupport(const Box2d& bounds, double x, double y) const {
    if (historyInDeviceSpace) {
      return Box2d(bounds.topLeft - Vector2d(x, y), bounds.bottomRight + Vector2d(x, y));
    }
    const Vector2d extent(
        std::abs(filterFromDevice.data[0]) * x + std::abs(filterFromDevice.data[2]) * y,
        std::abs(filterFromDevice.data[1]) * x + std::abs(filterFromDevice.data[3]) * y);
    return Box2d(bounds.topLeft - extent, bounds.bottomRight + extent);
  }

  void expandPrimitiveBounds(const FilterNode& node, Box2d& inputBounds) const {
    using namespace components;
    if (const auto* blur = std::get_if<filter_primitive::GaussianBlur>(&node.primitive)) {
      const double x = std::ceil((blur->stdDeviationX >= 0
                                      ? BoundedPositiveFilterPixels(toPixelX(blur->stdDeviationX))
                                      : 0.0) *
                                 3.0);
      const double y = std::ceil((blur->stdDeviationY >= 0
                                      ? BoundedPositiveFilterPixels(toPixelY(blur->stdDeviationY))
                                      : 0.0) *
                                 3.0);
      inputBounds = expandByDeviceSupport(inputBounds, x, y);
      return;
    }
    if (const auto* drop = std::get_if<filter_primitive::DropShadow>(&node.primitive)) {
      expandDropShadow(*drop, inputBounds);
      return;
    }
    if (const auto* morphology = std::get_if<filter_primitive::Morphology>(&node.primitive);
        morphology && morphology->op == filter_primitive::Morphology::Operator::Dilate) {
      if (morphology->radiusX < 0 || morphology->radiusY < 0) {
        return;
      }
      const double x = std::round(BoundedPositiveFilterPixels(toPixelX(morphology->radiusX)));
      const double y = std::round(BoundedPositiveFilterPixels(toPixelY(morphology->radiusY)));
      inputBounds = expandByDeviceSupport(inputBounds, x, y);
    }
  }

  void expandDropShadow(const components::filter_primitive::DropShadow& drop,
                        Box2d& inputBounds) const {
    const double x = std::ceil((drop.stdDeviationX >= 0
                                    ? BoundedPositiveFilterPixels(toPixelX(drop.stdDeviationX))
                                    : 0.0) *
                               3.0);
    const double y = std::ceil((drop.stdDeviationY >= 0
                                    ? BoundedPositiveFilterPixels(toPixelY(drop.stdDeviationY))
                                    : 0.0) *
                               3.0);
    const Vector2d offset = toPixelOffset(drop.dx, drop.dy);
    const Vector2d rasterOffset(BoundedFilterOffsetPixels(offset.x),
                                BoundedFilterOffsetPixels(offset.y));
    const Vector2d boundedOffset =
        historyInDeviceSpace ? rasterOffset : filterFromDevice.transformVector(rasterOffset);
    const Box2d expanded = expandByDeviceSupport(inputBounds, x, y);
    const Box2d shadow(expanded.topLeft + boundedOffset, expanded.bottomRight + boundedOffset);
    inputBounds = Box2d::Union(inputBounds, shadow);
  }
};

}  // namespace donner::svg
