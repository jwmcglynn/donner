#pragma once

/// @file FilterGraph.h
/// @brief Filter graph data structures and executor for SVG filter effects.
///
/// Provides a self-contained filter graph representation and executor that processes
/// a sequence of filter primitive nodes against a source pixmap. The caller is responsible
/// for converting high-level SVG data (user-space coordinates, CSS colors) into pixel-space
/// parameters before building the graph.

#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "tiny_skia/Pixmap.h"
#include "tiny_skia/filter/Blend.h"
#include "tiny_skia/filter/ColorMatrix.h"
#include "tiny_skia/filter/ComponentTransfer.h"
#include "tiny_skia/filter/Composite.h"
#include "tiny_skia/filter/ConvolveMatrix.h"
#include "tiny_skia/filter/DisplacementMap.h"
#include "tiny_skia/filter/GaussianBlur.h"
#include "tiny_skia/filter/Lighting.h"
#include "tiny_skia/filter/Morphology.h"
#include "tiny_skia/filter/Turbulence.h"

namespace tiny_skia::filter {

/// Standard named inputs available to filter primitives.
enum class StandardInput : std::uint8_t {
  SourceGraphic,    ///< The original element rendering.
  SourceAlpha,      ///< Alpha channel of SourceGraphic (RGB = 0).
  FillPaint,        ///< The element's fill paint.
  StrokePaint,      ///< The element's stroke paint.
  BackgroundImage,  ///< The backdrop beneath the element, from \ref FilterGraph::backgroundInput.
  BackgroundAlpha,  ///< Alpha channel of BackgroundImage (RGB = 0).
};

/// Identifies the input to a filter primitive node.
struct NodeInput {
  /// The input is the output of the immediately preceding primitive (or SourceGraphic for the first
  /// primitive).
  struct Previous {};

  /// The input is a named result from a prior primitive's `result` attribute.
  struct Named {
    std::string name;
  };

  /// Variant of all input types.
  using Type = std::variant<Previous, StandardInput, Named>;

  Type value;  ///< The input specification.

  /// Construct an implicit previous-result input.
  NodeInput() : value(Previous{}) {}

  /// Construct from a standard input keyword.
  /* implicit */ NodeInput(StandardInput standard) : value(standard) {}

  /// Construct from a named result reference.
  /* implicit */ NodeInput(Named named) : value(std::move(named)) {}
};

/// Pixel-space rectangle.
struct PixelRect {
  double x = 0;
  double y = 0;
  double w = 0;
  double h = 0;
};

/// Filter primitive parameter types with owning storage.
///
/// All spatial parameters (sigma, offset, radius) are in pixel space - the caller must convert
/// from user space before building graph nodes.
namespace graph_primitive {

/// Parameters for feGaussianBlur.
struct GaussianBlur {
  double sigmaX = 0.0;  ///< Standard deviation in pixels (X).
  double sigmaY = 0.0;  ///< Standard deviation in pixels (Y).
  BlurEdgeMode edgeMode = BlurEdgeMode::None;
};

/// Parameters for feFlood.
struct Flood {
  std::uint8_t r = 0;    ///< Red (premultiplied sRGB).
  std::uint8_t g = 0;    ///< Green (premultiplied sRGB).
  std::uint8_t b = 0;    ///< Blue (premultiplied sRGB).
  std::uint8_t a = 255;  ///< Alpha.
};

/// Parameters for feOffset.
struct Offset {
  double dx = 0.0;  ///< Horizontal offset in pixels; a fractional part translates by subpixels.
  double dy = 0.0;  ///< Vertical offset in pixels; a fractional part translates by subpixels.
};

/// Parameters for feComposite.
struct Composite {
  CompositeOp op = CompositeOp::Over;
  double k1 = 0;
  double k2 = 0;
  double k3 = 0;
  double k4 = 0;
};

/// Parameters for feBlend.
struct Blend {
  BlendMode mode = BlendMode::Normal;
};

/// Parameters for feMerge. Inputs are stored on the GraphNode.
struct Merge {};

/// Parameters for feColorMatrix. Matrix is already resolved to the 5x4 form.
struct ColorMatrix {
  std::array<double, 20> matrix;
};

/// Parameters for feComponentTransfer with owning table storage.
struct ComponentTransfer {
  /// Owning transfer function (unlike TransferFunc which uses std::span).
  struct Func {
    TransferFuncType type = TransferFuncType::Identity;
    std::vector<double> tableValues;
    double slope = 1.0;
    double intercept = 0.0;
    double amplitude = 1.0;
    double exponent = 1.0;
    double offset = 0.0;
  };

  Func funcR;
  Func funcG;
  Func funcB;
  Func funcA;
};

/// Parameters for feConvolveMatrix with owning kernel storage.
struct ConvolveMatrix {
  int orderX = 3;
  int orderY = 3;
  std::vector<double> kernel;  ///< Owning kernel data (orderX * orderY).
  double divisor = 1.0;
  double bias = 0.0;
  int targetX = 1;
  int targetY = 1;
  ConvolveEdgeMode edgeMode = ConvolveEdgeMode::Duplicate;
  bool preserveAlpha = false;
  double kernelUnitLengthX = 1.0;
  double kernelUnitLengthY = 1.0;
};

/// Parameters for feMorphology.
struct Morphology {
  MorphologyOp op = MorphologyOp::Erode;
  int radiusX = 0;  ///< Horizontal radius in pixels.
  int radiusY = 0;  ///< Vertical radius in pixels.
};

/// Parameters for feTile. Tile region is derived from the input's subregion.
struct Tile {
  /// True when the filter-to-device transform is singular, so feTile outputs transparent black.
  bool singularTransform = false;
};

/// Parameters for feTurbulence.
struct Turbulence {
  TurbulenceParams params;
};

/// Parameters for feDisplacementMap.
struct DisplacementMap {
  DisplacementScaleMatrix scale;
  DisplacementChannel xChannel = DisplacementChannel::A;
  DisplacementChannel yChannel = DisplacementChannel::A;
};

/// Parameters for feDiffuseLighting.
struct DiffuseLighting {
  DiffuseLightingParams params;
};

/// Parameters for feSpecularLighting.
struct SpecularLighting {
  SpecularLightingParams params;
};

/// Parameters for feDropShadow (decomposed internally into flood+composite+offset+blur+merge).
struct DropShadow {
  std::uint8_t r = 0;    ///< Shadow color red (premultiplied sRGB).
  std::uint8_t g = 0;    ///< Shadow color green (premultiplied sRGB).
  std::uint8_t b = 0;    ///< Shadow color blue (premultiplied sRGB).
  std::uint8_t a = 255;  ///< Shadow color alpha.
  double dx = 0.0;       ///< Horizontal offset in pixels; may be fractional.
  double dy = 0.0;       ///< Vertical offset in pixels; may be fractional.
  double sigmaX = 0.0;   ///< Blur standard deviation X in pixels.
  double sigmaY = 0.0;   ///< Blur standard deviation Y in pixels.
};

/// Parameters for feImage. Image data is pre-loaded by the caller and stored here as premultiplied
/// RGBA pixels.
struct Image {
  /// Resampling kernel for placing the image into its target rectangle.
  enum class Sampling : std::uint8_t {
    Cubic,       ///< Mitchell-Netravali cubic (B = C = 1/3).
    Bilinear,    ///< Bilinear interpolation.
    CrispEdges,  ///< The nearest texel.
    Pixelated,   ///< Integer nearest-neighbor scale followed by bilinear.
  };

  std::vector<std::uint8_t> pixels;  ///< Premultiplied RGBA pixel data.
  int width = 0;                     ///< Image width in pixels.
  int height = 0;                    ///< Image height in pixels.
  /// Target rectangle within the filter output (pixel space). If empty, uses the full output.
  std::optional<PixelRect> targetRect;
  /// Image sampling policy selected by the source `<feImage>`.
  Sampling sampling = Sampling::Cubic;
};

}  // namespace graph_primitive

/// Variant holding all filter primitive types for graph nodes.
using GraphPrimitive = std::variant<
    graph_primitive::GaussianBlur, graph_primitive::Flood, graph_primitive::Offset,
    graph_primitive::Composite, graph_primitive::Blend, graph_primitive::Merge,
    graph_primitive::ColorMatrix, graph_primitive::ComponentTransfer,
    graph_primitive::ConvolveMatrix, graph_primitive::Morphology, graph_primitive::Tile,
    graph_primitive::Turbulence, graph_primitive::DisplacementMap, graph_primitive::DiffuseLighting,
    graph_primitive::SpecularLighting, graph_primitive::DropShadow, graph_primitive::Image>;

/// Affine transform coefficients for rotation-aware subregion clipping.
/// Maps pixel coordinates to filter (user) coordinates:
///   x' = a*x + c*y + e
///   y' = b*x + d*y + f
struct AffineTransform {
  double a = 1, b = 0, c = 0, d = 1, e = 0, f = 0;
};

/// A single node in the filter graph.
struct GraphNode {
  GraphPrimitive primitive;  ///< The filter operation.

  /// Input reference(s). A slot this list leaves unpopulated resolves exactly like an unspecified
  /// `in`/`in2` attribute: to the previous primitive's result, and to SourceGraphic only when the
  /// node is the first primitive in the graph. A Composite, Blend, or DisplacementMap node built
  /// with a single input therefore reads the previous result as its second input, never the
  /// source graphic.
  std::vector<NodeInput> inputs;

  std::optional<std::string> result;   ///< Named output (for `result` attribute).
  std::optional<PixelRect> subregion;  ///< Pixel-space primitive subregion (AABB, for clipping).

  /// Unclipped user-space primitive subregion for placement and rotation-aware clipping.
  std::optional<PixelRect> userSpaceSubregion;

  /// Per-node color space override. When set, overrides the graph-level `useLinearRGB`.
  /// true = linearRGB, false = sRGB.
  std::optional<bool> useLinearRGB;
};

/// Complete filter graph specification ready for execution.
struct FilterGraph {
  std::vector<GraphNode> nodes;           ///< Nodes in execution order.
  bool useLinearRGB = true;               ///< Convert to linearRGB for processing.
  bool clipSourceToFilterRegion = false;  ///< Zero SourceGraphic outside filterRegion before eval.

  std::optional<Pixmap> fillPaintInput;    ///< Optional FillPaint standard input (uint8 sRGB).
  std::optional<Pixmap> strokePaintInput;  ///< Optional StrokePaint standard input (uint8 sRGB).
  /// Optional BackgroundImage standard input (uint8 sRGB), with the source graphic's dimensions.
  /// BackgroundImage and BackgroundAlpha read transparent black when it is absent.
  std::optional<Pixmap> backgroundInput;

  /// Filter region in pixel space (clips subregions). If not set, uses full pixmap extent.
  std::optional<PixelRect> filterRegion;

  /// User-space filter region for rotation-aware source clipping.
  std::optional<PixelRect> userSpaceFilterRegion;

  /// Inverse transform (pixel -> filter/user space) for rotation-aware subregion clipping.
  std::optional<AffineTransform> filterFromDevice;
};

/// Execute a filter graph on a source pixmap.
///
/// The source pixmap is modified in place with the filter result. All spatial parameters
/// in the graph (sigma, offset, radius, subregion) must already be in pixel space.
///
/// @param sourceGraphic The rendered element content. Modified in-place on success.
/// @param graph The filter graph to execute.
/// @return true if a filter result was produced, false if the graph produced no output.
bool executeFilterGraph(Pixmap& sourceGraphic, const FilterGraph& graph);

}  // namespace tiny_skia::filter
