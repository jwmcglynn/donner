#include "donner/editor/PaintServerEditing.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <functional>
#include <iterator>
#include <map>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "donner/base/Box.h"
#include "donner/base/FormatNumber.h"
#include "donner/base/StringUtils.h"
#include "donner/base/xml/XMLQualifiedName.h"
#include "donner/css/CSS.h"
#include "donner/css/parser/ColorParser.h"
#include "donner/editor/EditorApp.h"
#include "donner/editor/EditorCommand.h"
#include "donner/editor/SelectionAabb.h"
#include "donner/editor/TransformSyntaxPreserving.h"
#include "donner/svg/SVGDefsElement.h"
#include "donner/svg/SVGGeometryElement.h"
#include "donner/svg/SVGGradientElement.h"
#include "donner/svg/SVGGraphicsElement.h"
#include "donner/svg/SVGLinearGradientElement.h"
#include "donner/svg/SVGRadialGradientElement.h"
#include "donner/svg/SVGStopElement.h"
#include "donner/svg/SVGStyleQuery.h"
#include "donner/svg/SVGTextElement.h"
#include "donner/svg/properties/PropertyRegistry.h"

namespace donner::editor {
namespace {

/// Gradient attributes inherited through `href` from a gradient of either type.
constexpr std::string_view kSharedTemplateAttributes[] = {"gradientUnits", "spreadMethod"};

using AttributeList = std::vector<std::pair<xml::XMLQualifiedName, std::string>>;

/// Resolved values of one stop, after offset clamping.
struct StopValues {
  double offset = 0.0;             ///< Offset in [0, 1], never below the previous stop's.
  css::RGBA color;                 ///< Computed color, opaque.
  double opacity = 1.0;            ///< Computed `stop-opacity`.
  std::uint8_t colorAlpha = 0xFF;  ///< Alpha of the computed `stop-color`, 0 for `transparent`.
};

/// Opacity a stop renders with: its `stop-opacity` times the alpha of its `stop-color`.
double EffectiveOpacity(const StopValues& values) {
  return values.opacity * (values.colorAlpha / 255.0);
}

/// Where a copy writes its stops' color and opacity.
enum class StopValueTarget : std::uint8_t {
  Attributes,   ///< Presentation attributes, when no stylesheet rule styles stops.
  InlineStyle,  ///< The `style` attribute, which overrides normal stylesheet rules.
};

/// A gradient as it renders: its own attributes plus those inherited through `href`.
struct GradientSnapshot {
  svg::SVGElement gradient;            ///< Gradient the target references.
  svg::ElementType type;               ///< Linear or radial.
  AttributeList attributes;            ///< Effective attributes, excluding `id` and `href`.
  std::vector<svg::SVGElement> stops;  ///< Effective stop elements, possibly a template's.
  std::vector<StopValues> stopValues;  ///< Values of \ref stops.
  svg::GradientUnits units = svg::GradientUnits::Default;  ///< Effective `gradientUnits`.
  Transform2d userFromGradient;  ///< Effective transform, as the renderer applies it.
  std::optional<RcString> gradientTransformSource;  ///< `gradientTransform` of the source.
  /// Whether CSS may set the transform of this gradient or a copy of it: a stylesheet rule
  /// declares `transform` or `transform-origin`, or a chain gradient does in its inline style or
  /// `transform-origin` attribute. Transforms are then written as inline style.
  bool cssTransform = false;
  /// Whether a chain gradient authors the transform; otherwise it is the identity.
  bool transformAuthored = false;
  /// Whether an `!important` rule sets the referenced gradient's transform or its origin, which
  /// no write can override.
  bool importantTransform = false;
};

/// A gradient after copy-before-write: the element that receives the edit and its stops.
struct WritableGradient {
  GradientSnapshot snapshot;           ///< Values before the edit.
  svg::SVGElement gradient;            ///< The original when editing in place, else the copy.
  std::vector<svg::SVGElement> stops;  ///< Stops of \ref gradient, aligned with the snapshot.
};

/// A gradient element queued for insertion, with its stops.
struct InsertedGradient {
  svg::SVGElement gradient;            ///< New gradient element.
  std::vector<svg::SVGElement> stops;  ///< Its new stop elements, in order.
};

/// Target elements that show one gradient, and whether editing it requires a copy.
struct GradientPlan {
  GradientSnapshot snapshot;              ///< Gradient as it renders.
  std::vector<svg::SVGElement> elements;  ///< Target elements showing the gradient.
  bool needsCopy = false;                 ///< True when another user or a template exists.
  bool animated = false;  ///< True when the gradient or its stops have animation children.
};

std::string FormatNumber(double value) {
  return donner::detail::FormatNumberForSVG(value);
}

/// \p value as the double nearest the shortest decimal fraction that reads back as the same
/// float, so an offset written as 0.3 reads back as 0.3 rather than as the float's binary
/// expansion. Nine places cover every float in [0, 1]; other values keep their expansion.
double ShortestDecimal(float value) {
  double scale = 1.0;
  for (int places = 0; places <= 9; ++places, scale *= 10.0) {
    // Integer over power of ten is one correctly rounded division: the double nearest the decimal.
    const double candidate = std::round(static_cast<double>(value) * scale) / scale;
    if (static_cast<float>(candidate) == value) {
      return candidate;
    }
  }
  return value;
}

/// A stop offset as written: at the float precision the document keeps it in.
std::string FormatOffset(double offset) {
  return FormatNumber(ShortestDecimal(static_cast<float>(offset)));
}

std::string OpaqueHex(css::RGBA color) {
  color.a = 0xFF;
  return color.toHexString();
}

/// `transform-origin` under which a CSS `transform` maps coordinates like `gradientTransform`.
constexpr std::string_view kZeroOrigin = "0 0";

/// \p destFromSource as a CSS `matrix()` function, valid in both CSS and SVG syntax.
std::string CssMatrix(const Transform2d& destFromSource) {
  std::string result = "matrix(";
  for (std::size_t i = 0; i < 6; ++i) {
    result += (i == 0 ? "" : ", ") + FormatNumber(destFromSource.data[i]);
  }
  return result + ")";
}

/**
 * Replace the transform of copied gradient \p attributes with \p userFromGradient in inline style,
 * which normal stylesheet rules cannot override. The copy's own inline style is dropped: stops are
 * written with computed values, so it could only have styled the transform.
 */
void SetInlineTransform(AttributeList& attributes, const Transform2d& userFromGradient) {
  std::erase_if(attributes, [](const auto& attribute) {
    const xml::XMLQualifiedName& name = attribute.first;
    return name.namespacePrefix.empty() &&
           (name == "style" || name == "gradientTransform" || name == "transform-origin");
  });
  attributes.emplace_back(xml::XMLQualifiedName("style"),
                          "transform: " + CssMatrix(userFromGradient) +
                              "; transform-origin: " + std::string(kZeroOrigin));
}

std::string PaintUrl(std::string_view id) {
  return "url(#" + std::string(id) + ")";
}

bool IsIdentifierCharacter(char c) {
  return StringUtils::IsAsciiAlpha(c) || StringUtils::IsAsciiDigit(c) || c == '-' || c == '_';
}

/// Whether \p id can be written in `url(#id)` and a `#id` selector without escaping.
bool IsPlainIdentifier(std::string_view id) {
  return !id.empty() && id.size() <= 64u &&
         (StringUtils::IsAsciiAlpha(id.front()) || id.front() == '_') &&
         std::all_of(id.begin(), id.end(), IsIdentifierCharacter);
}

bool IsTemplateReference(const xml::XMLQualifiedNameRef& name) {
  return std::string_view(name.name) == "href" &&
         (name.namespacePrefix.empty() || std::string_view(name.namespacePrefix) == "xlink");
}

bool IsCopiedAttribute(const xml::XMLQualifiedNameRef& name) {
  return !(name.namespacePrefix.empty() && std::string_view(name.name) == "id") &&
         !IsTemplateReference(name);
}

AttributeList CopiedAttributes(const svg::SVGElement& element) {
  AttributeList result;
  for (const xml::XMLQualifiedNameRef& name : element.attributes()) {
    if (!IsCopiedAttribute(name)) {
      continue;
    }
    if (const std::optional<RcString> value = element.getAttribute(name)) {
      result.emplace_back(xml::XMLQualifiedName(name), std::string(std::string_view(*value)));
    }
  }
  return result;
}

/// Value of the unprefixed attribute \p name in \p attributes, if present.
std::optional<std::string_view> AttributeValue(const AttributeList& attributes,
                                               std::string_view name) {
  for (const auto& [attributeName, value] : attributes) {
    if (attributeName.namespacePrefix.empty() && attributeName == name) {
      return value;
    }
  }
  return std::nullopt;
}

/// Whether writing \p values to the named attributes would change any of them.
bool ChangesAttributes(const AttributeList& attributes,
                       std::span<const std::pair<std::string_view, std::string>> values) {
  return std::any_of(values.begin(), values.end(), [&attributes](const auto& entry) {
    return AttributeValue(attributes, entry.first) != std::optional<std::string_view>(entry.second);
  });
}

bool HasAttribute(const AttributeList& attributes, std::string_view name) {
  return std::any_of(attributes.begin(), attributes.end(), [name](const auto& attribute) {
    return attribute.first.namespacePrefix.empty() && attribute.first == name;
  });
}

std::vector<svg::SVGElement> StopChildren(const svg::SVGElement& gradient) {
  std::vector<svg::SVGElement> stops;
  for (auto child = gradient.firstChild(); child.has_value(); child = child->nextSibling()) {
    if (child->tryType() == svg::ElementType::Stop) {
      stops.push_back(*child);
    }
  }
  return stops;
}

/// First gradient in \p chain that defines \p name and may pass it to a gradient of \p type.
std::optional<svg::SVGElement> TemplateDefining(std::span<const svg::SVGElement> chain,
                                                std::string_view name, svg::ElementType type,
                                                bool requireSameType) {
  for (const svg::SVGElement& gradient : chain) {
    if (requireSameType && gradient.tryType() != type) {
      continue;
    }
    if (gradient.getAttribute(name).has_value()) {
      return gradient;
    }
  }
  return std::nullopt;
}

/// Copy \p name from the first gradient of \p chain that sets it, unless the gradient itself does.
/// The engine stops at any present value, even an invalid one, which selects the default.
void AddInheritedEnumAttribute(GradientSnapshot& snapshot, std::span<const svg::SVGElement> chain,
                               std::string_view name) {
  if (HasAttribute(snapshot.attributes, name)) {
    return;
  }
  const std::optional<svg::SVGElement> source =
      TemplateDefining(chain, name, snapshot.type, /*requireSameType=*/false);
  if (source.has_value()) {
    snapshot.attributes.emplace_back(xml::XMLQualifiedName(RcString(name)),
                                     std::string(std::string_view(*source->getAttribute(name))));
  }
}

template <typename Gradient>
using LengthAccessor = std::optional<Lengthd> (Gradient::*)() const;

constexpr std::array<std::pair<std::string_view, LengthAccessor<svg::SVGLinearGradientElement>>, 4>
    kLinearLengths{{{"x1", &svg::SVGLinearGradientElement::x1},
                    {"y1", &svg::SVGLinearGradientElement::y1},
                    {"x2", &svg::SVGLinearGradientElement::x2},
                    {"y2", &svg::SVGLinearGradientElement::y2}}};
constexpr std::array<std::pair<std::string_view, LengthAccessor<svg::SVGRadialGradientElement>>, 6>
    kRadialLengths{{{"cx", &svg::SVGRadialGradientElement::cx},
                    {"cy", &svg::SVGRadialGradientElement::cy},
                    {"r", &svg::SVGRadialGradientElement::r},
                    {"fx", &svg::SVGRadialGradientElement::fx},
                    {"fy", &svg::SVGRadialGradientElement::fy},
                    {"fr", &svg::SVGRadialGradientElement::fr}}};

/// Whether \p gradient sets the geometry length \p name to a value the engine accepted.
template <typename Gradient, std::size_t N>
bool SetsValidLength(
    const svg::SVGElement& gradient,
    const std::array<std::pair<std::string_view, LengthAccessor<Gradient>>, N>& accessors,
    std::string_view name) {
  const std::optional<Gradient> typed = gradient.tryCast<Gradient>();
  for (const auto& [accessorName, accessor] : accessors) {
    if (typed.has_value() && accessorName == name) {
      return ((*typed).*accessor)().has_value();
    }
  }
  return false;
}

/**
 * Set geometry length \p name to the value of the first gradient of \p chain whose own value the
 * engine accepted. A length that does not parse is ignored, so the engine inherits past it, and
 * geometry passes only between gradients of the same kind.
 */
void AddInheritedLength(GradientSnapshot& snapshot, std::span<const svg::SVGElement> chain,
                        std::string_view name) {
  std::erase_if(snapshot.attributes, [name](const auto& attribute) {
    return attribute.first.namespacePrefix.empty() && attribute.first == name;
  });
  for (const svg::SVGElement& gradient : chain) {
    if (SetsValidLength(gradient, kLinearLengths, name) ||
        SetsValidLength(gradient, kRadialLengths, name)) {
      snapshot.attributes.emplace_back(xml::XMLQualifiedName(RcString(name)),
                                       std::string(std::string_view(*gradient.getAttribute(name))));
      return;
    }
  }
}

/// Whether the engine counts \p child as content: descriptive elements do not.
bool IsContentChild(const svg::SVGElement& child) {
  const svg::ElementType type = child.type();
  return type != svg::ElementType::Title && type != svg::ElementType::Desc &&
         type != svg::ElementType::Metadata;
}

bool HasContentChildren(const svg::SVGElement& gradient) {
  for (auto child = gradient.firstChild(); child.has_value(); child = child->nextSibling()) {
    if (IsContentChild(*child)) {
      return true;
    }
  }
  return false;
}

/// Stops that render for a gradient: those of the first gradient in \p chain with any content,
/// which may be none when that content has no `<stop>`.
std::vector<svg::SVGElement> EffectiveStops(std::span<const svg::SVGElement> chain) {
  for (const svg::SVGElement& gradient : chain) {
    if (HasContentChildren(gradient)) {
      return StopChildren(gradient);
    }
  }
  return {};
}

std::vector<StopValues> ReadStopValues(std::span<const svg::SVGElement> stops) {
  std::vector<StopValues> values;
  double previousOffset = 0.0;
  for (const svg::SVGElement& element : stops) {
    const svg::SVGStopElement stop = element.cast<svg::SVGStopElement>();
    const double offset =
        std::max(previousOffset, std::clamp(ShortestDecimal(stop.offset()), 0.0, 1.0));
    const css::RGBA color = stop.computedStopColor().resolve(css::RGBA(0, 0, 0, 0xFF), 1.0f);
    values.push_back({.offset = offset,
                      .color = css::RGBA(color.r, color.g, color.b, 0xFF),
                      .opacity = std::clamp(stop.computedStopOpacity(), 0.0, 1.0),
                      .colorAlpha = color.a});
    previousOffset = offset;
  }
  return values;
}

/**
 * Read units, and the transform of the first chain gradient that authors one through its attribute
 * or CSS, as the engine does. The snapshot's `gradientTransform` attribute becomes that source's,
 * since an attribute that did not parse is ignored.
 */
void ReadUnitsAndTransform(GradientSnapshot& snapshot, std::span<const svg::SVGElement> chain) {
  if (const auto source =
          TemplateDefining(chain, "gradientUnits", snapshot.type, /*requireSameType=*/false)) {
    snapshot.units = source->cast<svg::SVGGradientElement>().gradientUnits();
  }
  std::erase_if(snapshot.attributes, [](const auto& attribute) {
    return attribute.first.namespacePrefix.empty() && attribute.first == "gradientTransform";
  });
  for (const svg::SVGElement& gradient : chain) {
    if (const std::optional<Transform2d> userFromGradient =
            gradient.cast<svg::SVGGradientElement>().authoredGradientTransform()) {
      snapshot.userFromGradient = *userFromGradient;
      snapshot.transformAuthored = true;
      snapshot.gradientTransformSource = gradient.getAttribute("gradientTransform");
      break;
    }
  }
  if (snapshot.gradientTransformSource.has_value()) {
    snapshot.attributes.emplace_back(
        xml::XMLQualifiedName("gradientTransform"),
        std::string(std::string_view(*snapshot.gradientTransformSource)));
  }
}

GradientSnapshot SnapshotGradient(const PaintServerUsageIndex::TemplateChain& chain) {
  const svg::SVGElement& gradient = chain.gradients.front();
  GradientSnapshot snapshot{
      .gradient = gradient, .type = gradient.type(), .attributes = CopiedAttributes(gradient)};
  for (const std::string_view name : kSharedTemplateAttributes) {
    AddInheritedEnumAttribute(snapshot, chain.gradients, name);
  }
  // Geometry passes only between gradients of the same kind.
  std::vector<svg::SVGElement> sameKind;
  std::copy_if(chain.gradients.begin(), chain.gradients.end(), std::back_inserter(sameKind),
               [&snapshot](const svg::SVGElement& link) { return link.type() == snapshot.type; });
  if (snapshot.type == svg::ElementType::LinearGradient) {
    for (const auto& entry : kLinearLengths) {
      AddInheritedLength(snapshot, sameKind, entry.first);
    }
  } else {
    for (const auto& entry : kRadialLengths) {
      AddInheritedLength(snapshot, sameKind, entry.first);
    }
  }
  snapshot.stops = EffectiveStops(chain.gradients);
  snapshot.stopValues = ReadStopValues(snapshot.stops);
  ReadUnitsAndTransform(snapshot, chain.gradients);
  return snapshot;
}

/// Local bounds of a text element or a container, mapped from its descendants' document bounds.
std::optional<Box2d> DescendantLocalBounds(const svg::SVGElement& element) {
  if (!element.isa<svg::SVGGraphicsElement>()) {
    return std::nullopt;
  }
  const Transform2d elementFromWorld = element.cast<svg::SVGGraphicsElement>().elementFromWorld();
  std::optional<Box2d> result;
  const auto addWorldBounds = [&](const std::optional<Box2d>& world) {
    if (world.has_value()) {
      const Box2d local = elementFromWorld.transformBox(*world);
      result = result.has_value() ? Box2d::Union(*result, local) : local;
    }
  };
  for (const svg::SVGGeometryElement& geometry : CollectRenderableGeometry(element)) {
    addWorldBounds(geometry.worldBounds());
  }
  for (const svg::SVGTextElement& text : CollectRenderableTextRoots(element)) {
    addWorldBounds(TextWorldInkBounds(text));
  }
  return result;
}

/// Bounds of \p element in its own user space, where `userSpaceOnUse` coordinates live.
std::optional<Box2d> LocalPaintBounds(const svg::SVGElement& element) {
  if (element.isa<svg::SVGGeometryElement>()) {
    const std::optional<Path> spline = element.cast<svg::SVGGeometryElement>().computedSpline();
    return spline.has_value() ? std::optional<Box2d>(spline->bounds()) : std::nullopt;
  }
  return DescendantLocalBounds(element);
}

bool IsLightColor(const css::RGBA& color) {
  const double luminance = 0.2126 * color.r + 0.7152 * color.g + 0.0722 * color.b;
  return luminance > 0.5 * 255.0;
}

css::RGBA InterpolateColor(const css::RGBA& from, const css::RGBA& to, double t) {
  const auto mix = [t](std::uint8_t a, std::uint8_t b) {
    return static_cast<std::uint8_t>(std::lround(a + (b - a) * t));
  };
  return css::RGBA(mix(from.r, to.r), mix(from.g, to.g), mix(from.b, to.b), 0xFF);
}

/// Color and opacity a gradient shows at \p offset.
StopValues SampleStops(std::span<const StopValues> stops, double offset) {
  if (stops.empty()) {
    return StopValues{.offset = offset, .color = css::RGBA(0, 0, 0, 0xFF)};
  }
  if (offset <= stops.front().offset) {
    return StopValues{
        .offset = offset, .color = stops.front().color, .opacity = EffectiveOpacity(stops.front())};
  }
  for (std::size_t i = 1; i < stops.size(); ++i) {
    if (offset <= stops[i].offset) {
      const StopValues& before = stops[i - 1];
      const StopValues& after = stops[i];
      const double span = after.offset - before.offset;
      const double t = span > 0.0 ? (offset - before.offset) / span : 1.0;
      const double opacity =
          EffectiveOpacity(before) + (EffectiveOpacity(after) - EffectiveOpacity(before)) * t;
      return StopValues{.offset = offset,
                        .color = InterpolateColor(before.color, after.color, t),
                        .opacity = opacity};
    }
  }
  return StopValues{
      .offset = offset, .color = stops.back().color, .opacity = EffectiveOpacity(stops.back())};
}

/// Whether \p name is a stop attribute that a copy replaces with computed values.
bool IsRecomputedStopAttribute(const xml::XMLQualifiedName& name) {
  if (!name.namespacePrefix.empty()) {
    return false;
  }
  const std::string_view local(name.name);
  return local == "style" || local == "class" || local == "stop-color" || local == "stop-opacity";
}

/**
 * Append a stop's \p color (with its alpha) and \p opacity to \p attributes, written to
 * \p target. Inline style always carries both properties so that a stylesheet rule declaring
 * either cannot apply to the stop; attributes omit an opacity of 1, the initial value.
 */
void AddStopColorAndOpacity(AttributeList& attributes, const css::RGBA& color, double opacity,
                            StopValueTarget target) {
  const std::string colorValue = color.toHexString();
  if (target == StopValueTarget::InlineStyle) {
    attributes.emplace_back(
        xml::XMLQualifiedName("style"),
        "stop-color: " + colorValue + "; stop-opacity: " + FormatNumber(opacity));
    return;
  }
  attributes.emplace_back(xml::XMLQualifiedName("stop-color"), colorValue);
  if (opacity < 1.0) {
    attributes.emplace_back(xml::XMLQualifiedName("stop-opacity"), FormatNumber(opacity));
  }
}

/// Attributes of a new stop at \p offset with an opaque \p color and \p opacity.
AttributeList StopAttributes(double offset, const css::RGBA& color, double opacity,
                             StopValueTarget target) {
  AttributeList attributes{{xml::XMLQualifiedName("offset"), FormatOffset(offset)}};
  AddStopColorAndOpacity(attributes, css::RGBA(color.r, color.g, color.b, 0xFF), opacity, target);
  return attributes;
}

/**
 * Attributes for copies of \p snapshot's stops. Color (keeping its alpha) and opacity are written
 * from computed values, so a copy placed elsewhere renders the same even when the original's stops
 * were styled by stylesheet rules, `currentColor`, inheritance or a translucent color. \p target
 * must be \ref StopValueTarget::InlineStyle when any stylesheet rule declares a stop property,
 * since such a rule may also match the copy's stops.
 */
std::vector<AttributeList> FlattenedStops(const GradientSnapshot& snapshot,
                                          StopValueTarget target) {
  std::vector<AttributeList> stops;
  for (std::size_t i = 0; i < snapshot.stops.size(); ++i) {
    AttributeList attributes = CopiedAttributes(snapshot.stops[i]);
    std::erase_if(attributes,
                  [](const auto& attribute) { return IsRecomputedStopAttribute(attribute.first); });
    const StopValues& values = snapshot.stopValues[i];
    const css::RGBA color(values.color.r, values.color.g, values.color.b, values.colorAlpha);
    AddStopColorAndOpacity(attributes, color, values.opacity, target);
    stops.push_back(std::move(attributes));
  }
  return stops;
}

bool HasAnimationChild(const svg::SVGElement& element) {
  for (auto child = element.firstChild(); child.has_value(); child = child->nextSibling()) {
    if (IsAnimationElement(*child)) {
      return true;
    }
  }
  return false;
}

/// Whether any gradient in \p chain, or any stop of \p snapshot, is animated. A copy cannot
/// carry those animations, so it would not render like the original.
bool IsAnimatedGradient(std::span<const svg::SVGElement> chain, const GradientSnapshot& snapshot) {
  return std::any_of(chain.begin(), chain.end(), HasAnimationChild) ||
         std::any_of(snapshot.stops.begin(), snapshot.stops.end(), HasAnimationChild);
}

/// Stops of a new gradient: copies of \p existing when present, else \p color fading to white, or
/// to black when \p color is light.
std::vector<AttributeList> NewGradientStops(const std::optional<GradientSnapshot>& existing,
                                            const css::RGBA& color, StopValueTarget target) {
  std::vector<AttributeList> stops;
  if (existing.has_value() && !existing->stops.empty()) {
    return FlattenedStops(*existing, target);
  }
  const css::RGBA end =
      IsLightColor(color) ? css::RGBA(0, 0, 0, 0xFF) : css::RGBA(0xFF, 0xFF, 0xFF, 0xFF);
  stops.push_back(StopAttributes(0.0, color, color.a / 255.0, target));
  stops.push_back(StopAttributes(1.0, end, 1.0, target));
  return stops;
}

AttributeList NewGradientGeometry(PaintKind kind, const Box2d& bounds) {
  AttributeList attributes{{xml::XMLQualifiedName("gradientUnits"), "userSpaceOnUse"}};
  const Vector2d center = (bounds.topLeft + bounds.bottomRight) * 0.5;
  const auto add = [&attributes](std::string_view name, double value) {
    attributes.emplace_back(xml::XMLQualifiedName(RcString(name)), FormatNumber(value));
  };
  if (kind == PaintKind::RadialGradient) {
    add("cx", center.x);
    add("cy", center.y);
    add("r", std::max(bounds.width(), bounds.height()) / 2.0);
    return attributes;
  }
  const bool horizontal = bounds.width() > 0.0 || bounds.height() <= 0.0;
  add("x1", horizontal ? bounds.topLeft.x : center.x);
  add("y1", horizontal ? center.y : bounds.topLeft.y);
  add("x2", horizontal ? bounds.bottomRight.x : center.x);
  add("y2", horizontal ? center.y : bounds.bottomRight.y);
  return attributes;
}

std::string_view SpreadMethodName(svg::GradientSpreadMethod spreadMethod) {
  switch (spreadMethod) {
    case svg::GradientSpreadMethod::Pad: return "pad";
    case svg::GradientSpreadMethod::Reflect: return "reflect";
    case svg::GradientSpreadMethod::Repeat: return "repeat";
  }
  return "pad";
}

/// Every non-empty `id` in the subtree of \p root.
std::set<std::string> DocumentIds(const svg::SVGElement& root) {
  std::set<std::string> ids;
  std::vector<svg::SVGElement> pending{root};
  while (!pending.empty()) {
    const svg::SVGElement element = pending.back();
    pending.pop_back();
    if (const RcString id = element.id(); !id.empty()) {
      ids.emplace(std::string_view(id));
    }
    for (auto child = element.firstChild(); child.has_value(); child = child->nextSibling()) {
      pending.push_back(*child);
    }
  }
  return ids;
}

std::optional<svg::SVGElement> RootDefs(const svg::SVGElement& root) {
  for (auto child = root.firstChild(); child.has_value(); child = child->nextSibling()) {
    if (child->tryType() == svg::ElementType::Defs) {
      return child;
    }
  }
  return std::nullopt;
}

/// One paint edit: analysis of the flushed document, then the queued commands of a single undo
/// entry.
class PaintEditSession {
public:
  PaintEditSession(EditorApp& app, PaintEditTarget target)
      : app_(app),
        document_(app.document().document()),
        access_(document_.writeAccess()),
        before_(document_.source()),
        index_(document_),
        target_(std::move(target)),
        members_(target_),
        paint_(ClassifyTargetPaint(index_, target_)) {}

  [[nodiscard]] const TargetPaint& paint() const { return paint_; }

  /// Whether every reference in the document is known, so new ids are safe to allocate.
  [[nodiscard]] bool usersKnown() const { return index_.complete(); }
  [[nodiscard]] EditorApp& app() { return app_; }

  /// Snapshot of the gradient an element shows, resolved through its templates.
  [[nodiscard]] GradientSnapshot snapshot(const svg::SVGElement& gradient) const {
    return SnapshotGradient(index_.templateChain(gradient));
  }

  /// Group the target elements by the gradient they show, and decide which groups need a copy.
  [[nodiscard]] std::vector<GradientPlan> planGradients() {
    std::vector<GradientPlan> plans;
    for (const ElementPaint& element : paint_.elements) {
      if (!element.gradient.has_value()) {
        continue;
      }
      const auto existing = std::find_if(plans.begin(), plans.end(), [&](const GradientPlan& plan) {
        return plan.snapshot.gradient == *element.gradient;
      });
      if (existing != plans.end()) {
        existing->elements.push_back(element.element);
      } else {
        plans.push_back(planGradient(*element.gradient, element.element));
      }
    }
    return plans;
  }

  /// Give the plan's elements a gradient they alone use, copying when the plan requires it.
  WritableGradient makeWritable(const GradientPlan& plan) {
    if (!plan.needsCopy) {
      return WritableGradient{plan.snapshot, plan.snapshot.gradient, plan.snapshot.stops};
    }
    const std::string id = allocateId(CopyIdBase(plan));
    AttributeList attributes = plan.snapshot.attributes;
    // A copy of a gradient without a transform needs none; a rule matching the copy would also
    // have matched the original.
    if (plan.snapshot.cssTransform && plan.snapshot.transformAuthored) {
      SetInlineTransform(attributes, plan.snapshot.userFromGradient);
    }
    InsertedGradient inserted = insertGradient(plan.snapshot.type, id, attributes,
                                               FlattenedStops(plan.snapshot, newStopTarget()));
    for (const svg::SVGElement& element : plan.elements) {
      repoint(element, PaintUrl(id));
    }
    return WritableGradient{plan.snapshot, inserted.gradient, std::move(inserted.stops)};
  }

  /// Insert a new gradient for \p element and point the element at it.
  void insertNewGradient(const ElementPaint& element, PaintKind kind) {
    const Box2d bounds =
        LocalPaintBounds(element.element).value_or(Box2d(Vector2d(0, 0), Vector2d(1, 1)));
    std::optional<GradientSnapshot> existing;
    if (element.gradient.has_value()) {
      existing = snapshot(*element.gradient);
    }
    const svg::ElementType type = kind == PaintKind::RadialGradient
                                      ? svg::ElementType::RadialGradient
                                      : svg::ElementType::LinearGradient;
    const std::string id = allocateId(NewIdBase(element.element, kind));
    insertGradient(type, id, NewGradientGeometry(kind, bounds),
                   NewGradientStops(existing, SolidColorOf(element), newStopTarget()));
    repoint(element.element, PaintUrl(id));
  }

  /// Point \p element's paint at \p value through its inline style, dropping a presentation
  /// attribute of the same property that the inline style now overrides.
  void repoint(const svg::SVGElement& element, std::string_view value) {
    const std::string_view name = PaintPropertyName(target_.property);
    const std::pair<std::string_view, std::string_view> declaration{name, value};
    if (!app_.setStylePropertiesOnElement(element, std::span(&declaration, 1))) {
      // The inline style could not be merged; keep the element's existing references intact.
      return;
    }
    if (element.getAttribute(name).has_value()) {
      app_.applyMutation(EditorCommand::RemoveAttributeCommand(element, std::string(name)));
    }
    repointed_.push_back(element);
    repointedEntities_.insert(element.entity());
    queued_ = true;
  }

  /// Queue an attribute write on a gradient or stop that this session may edit.
  void setAttribute(const svg::SVGElement& element, std::string_view name, std::string value) {
    app_.applyMutation(
        EditorCommand::SetAttributeCommand(element, std::string(name), std::move(value)));
    queued_ = true;
  }

  /// Queue an attribute removal on a gradient or stop that this session may edit.
  void removeAttribute(const svg::SVGElement& element, std::string_view name) {
    if (element.getAttribute(name).has_value()) {
      app_.applyMutation(EditorCommand::RemoveAttributeCommand(element, std::string(name)));
      queued_ = true;
    }
  }

  /**
   * Write \p userFromGradient as \p gradient's inline `transform`, pivoted about the origin, which
   * wins over normal stylesheet rules and the `gradientTransform` attribute it replaces.
   */
  void writeInlineTransform(const svg::SVGElement& gradient, const Transform2d& userFromGradient) {
    const std::string transform = CssMatrix(userFromGradient);
    const std::array<std::pair<std::string_view, std::string_view>, 2> declarations{
        {{"transform", transform}, {"transform-origin", kZeroOrigin}}};
    if (!app_.setStylePropertiesOnElement(gradient, declarations)) {
      // The inline style could not be merged; leave the gradient's transform as it is.
      return;
    }
    queued_ = true;
    removeAttribute(gradient, "gradientTransform");
    removeAttribute(gradient, "transform-origin");
  }

  /// Queue a raw command that belongs to this session's undo entry.
  void apply(EditorCommand command) {
    app_.applyMutation(std::move(command));
    queued_ = true;
  }

  /**
   * Write a stop presentation property where it wins the cascade: the inline style when the stop
   * edited in place declares the property in its inline style or a matching stylesheet rule, or
   * when the stop is a copy and some stylesheet rule declares the property; otherwise the
   * presentation attribute. A copy's stop does not exist in the analyzed document, so any rule
   * that declares the property is assumed to match it.
   */
  void writeStopProperty(const svg::SVGElement& sourceStop, const svg::SVGElement& stop,
                         std::string_view name, const std::string& value) {
    const bool inlineStyle =
        stop == sourceStop ? styleDeclares(sourceStop, name) : anyRuleDeclares(name);
    const std::pair<std::string_view, std::string_view> declaration{name, value};
    if (inlineStyle && app_.setStylePropertiesOnElement(stop, std::span(&declaration, 1))) {
      queued_ = true;
      return;
    }
    setAttribute(stop, name, value);
  }

  /// Remove gradients whose last user this session dropped, then record the undo entry.
  PaintEditResult finish(std::string label) {
    if (!queued_) {
      return PaintEditResult::NoChange;
    }
    for (const svg::SVGElement& gradient : unusedGradients()) {
      app_.applyMutation(EditorCommand::DeleteElementCommand(gradient));
    }
    app_.recordDocumentSourceUndoOnNextFlush(std::move(label), document_.svgElement(),
                                             std::move(before_), /*preserveSelection=*/true);
    return PaintEditResult::Applied;
  }

  /// Where new and copied stops get their values: inline style when a stylesheet rule declares a
  /// stop property, since the rule may match them.
  StopValueTarget newStopTarget() {
    return anyRuleDeclares("stop-color") || anyRuleDeclares("stop-opacity")
               ? StopValueTarget::InlineStyle
               : StopValueTarget::Attributes;
  }

private:
  GradientPlan planGradient(const svg::SVGElement& gradient, const svg::SVGElement& element) {
    const PaintServerUsageIndex::TemplateChain chain = index_.templateChain(gradient);
    const GradientUsers users = index_.usersOf(gradient);
    const bool foreignUser =
        std::any_of(users.users.begin(), users.users.end(),
                    [this](const GradientUser& user) { return !members_.contains(user); });
    GradientSnapshot snapshot = SnapshotGradient(chain);
    snapshot.cssTransform = cssMayTransform(chain.gradients);
    snapshot.importantTransform =
        ruleDeclares(gradient, "transform", /*importantOnly=*/true) ||
        ruleDeclares(gradient, "transform-origin", /*importantOnly=*/true);
    const bool animated = IsAnimatedGradient(chain.gradients, snapshot);
    return GradientPlan{
        .snapshot = std::move(snapshot),
        .elements = {element},
        .needsCopy = foreignUser || index_.pinned(gradient) || chain.gradients.size() > 1u,
        .animated = animated};
  }

  static css::RGBA SolidColorOf(const ElementPaint& element) {
    return element.color.has_value()
               ? element.element.getComputedStyle().resolveColor(*element.color)
               : css::RGBA(0, 0, 0, 0xFF);
  }

  static std::string ElementIdBase(const svg::SVGElement& element) {
    const RcString id = element.id();
    return IsPlainIdentifier(std::string_view(id)) ? std::string(std::string_view(id))
                                                   : std::string();
  }

  std::string CopyIdBase(const GradientPlan& plan) const {
    const std::string elementId = ElementIdBase(plan.elements.front());
    if (!elementId.empty()) {
      return elementId + "-" + std::string(PaintPropertyName(target_.property));
    }
    const std::string gradientId = ElementIdBase(plan.snapshot.gradient);
    return gradientId.empty() ? std::string("gradient") : gradientId + "-copy";
  }

  std::string NewIdBase(const svg::SVGElement& element, PaintKind kind) const {
    const std::string elementId = ElementIdBase(element);
    if (!elementId.empty()) {
      return elementId + "-" + std::string(PaintPropertyName(target_.property));
    }
    return kind == PaintKind::RadialGradient ? "radial-gradient" : "linear-gradient";
  }

  /**
   * The first of `base`, `base-2`, `base-3`, ... that no element has, no unresolved reference
   * names (a new element with that id would capture the reference), and this session has not
   * already used. The sets are finite, so a free id always exists.
   */
  std::string allocateId(const std::string& base) {
    if (!documentIds_.has_value()) {
      documentIds_ = DocumentIds(document_.svgElement());
    }
    for (std::size_t suffix = 1;; ++suffix) {
      const std::string id = suffix == 1 ? base : base + "-" + std::to_string(suffix);
      if (!allocatedIds_.contains(id) && !documentIds_->contains(id) &&
          !index_.namesUnavailableId(id)) {
        allocatedIds_.insert(id);
        return id;
      }
    }
  }

  svg::SVGElement ensureDefs() {
    if (defs_.has_value()) {
      return *defs_;
    }
    const svg::SVGElement root = document_.svgElement();
    defs_ = RootDefs(root);
    if (!defs_.has_value()) {
      defs_ = svg::SVGDefsElement::Create(document_);
      apply(EditorCommand::InsertElementCommand(root, *defs_, root.firstChild()));
    }
    return *defs_;
  }

  svg::SVGElement createGradientElement(svg::ElementType type) {
    if (type == svg::ElementType::RadialGradient) {
      return svg::SVGRadialGradientElement::Create(document_);
    }
    return svg::SVGLinearGradientElement::Create(document_);
  }

  InsertedGradient insertGradient(svg::ElementType type, const std::string& id,
                                  const AttributeList& attributes,
                                  const std::vector<AttributeList>& stops) {
    const svg::SVGElement defs = ensureDefs();
    svg::SVGElement gradient = createGradientElement(type);
    gradient.setAttribute("id", id);
    for (const auto& [name, value] : attributes) {
      gradient.setAttribute(name, value);
    }
    apply(EditorCommand::InsertElementCommand(defs, gradient));
    InsertedGradient inserted{.gradient = gradient};
    for (const AttributeList& stopAttributes : stops) {
      svg::SVGElement stop = svg::SVGStopElement::Create(document_);
      for (const auto& [name, value] : stopAttributes) {
        stop.setAttribute(name, value);
      }
      apply(EditorCommand::InsertElementCommand(gradient, stop));
      inserted.stops.push_back(stop);
    }
    return inserted;
  }

  bool styleDeclares(const svg::SVGElement& element, std::string_view name) {
    if (const std::optional<RcString> style = element.getAttribute("style")) {
      for (const css::Declaration& declaration :
           css::CSS::ParseStyleAttribute(std::string_view(*style))) {
        if (declaration.name.equalsIgnoreCase(name)) {
          return true;
        }
      }
    }
    return ruleDeclares(element, name);
  }

  /// Declared property names of every author stylesheet rule, keyed by stylesheet and index.
  /// A property a stylesheet rule declares, and whether it is `!important`.
  struct RuleName {
    std::string name;
    bool important = false;
  };
  using RuleNames = std::map<std::pair<Entity, std::size_t>, std::vector<RuleName>>;

  const RuleNames& ruleNames() {
    if (!ruleNames_.has_value()) {
      ruleNames_.emplace();
      for (const svg::SVGStylesheetRule& rule : svg::CollectStylesheetRules(document_)) {
        auto& names = (*ruleNames_)[{rule.stylesheetEntity, rule.ruleIndex}];
        for (const svg::SVGStylesheetDeclaration& entry : rule.declarations) {
          names.push_back(
              {std::string(std::string_view(entry.declaration.name)), entry.declaration.important});
        }
      }
    }
    return *ruleNames_;
  }

  static bool NamesInclude(const std::vector<RuleName>& names, std::string_view name,
                           bool importantOnly = false) {
    return std::any_of(
        names.begin(), names.end(), [name, importantOnly](const RuleName& candidate) {
          return (candidate.important || !importantOnly) &&
                 StringUtils::Equals<StringComparison::IgnoreCase>(candidate.name, name);
        });
  }

  /// Whether a stylesheet rule matching \p element declares \p name, `!important` when
  /// \p importantOnly.
  bool ruleDeclares(const svg::SVGElement& element, std::string_view name,
                    bool importantOnly = false) {
    const RuleNames& rules = ruleNames();
    if (rules.empty()) {
      return false;
    }
    for (const svg::SVGMatchedStyleRule& match :
         svg::CollectMatchedStyleRules(element, /*includeDeclarations=*/false)) {
      const auto found = rules.find({match.stylesheetEntity, match.ruleIndex});
      if (found != rules.end() && NamesInclude(found->second, name, importantOnly)) {
        return true;
      }
    }
    return false;
  }

  /// Whether CSS may set the transform of the gradient of \p chain, or of a copy of it, which may
  /// match any rule.
  bool cssMayTransform(std::span<const svg::SVGElement> chain) {
    if (anyRuleDeclares("transform") || anyRuleDeclares("transform-origin")) {
      return true;
    }
    return std::any_of(chain.begin(), chain.end(), [this](const svg::SVGElement& gradient) {
      return styleDeclares(gradient, "transform") || styleDeclares(gradient, "transform-origin") ||
             gradient.getAttribute("transform-origin").has_value();
    });
  }

  /// Whether any stylesheet rule declares \p name, whatever it matches.
  bool anyRuleDeclares(std::string_view name) {
    const RuleNames& rules = ruleNames();
    return std::any_of(rules.begin(), rules.end(),
                       [name](const auto& rule) { return NamesInclude(rule.second, name); });
  }

  /// References that disappear because a repointed element's inline style now names another paint
  /// and its presentation attribute for the property is removed.
  [[nodiscard]] bool isDropped(const GradientUser& user) const {
    const bool rewritten = user.kind == GradientReferenceKind::PresentationAttribute ||
                           user.kind == GradientReferenceKind::InlineStyle;
    return rewritten && user.property == target_.property &&
           repointedEntities_.contains(user.element.entity());
  }

  /// Gradients that had users before this session and have none after it. A gradient with no
  /// users before the session is never removed.
  [[nodiscard]] std::vector<svg::SVGElement> unusedGradients() const {
    // An incomplete index may have missed users, so nothing is provably unused.
    if (!index_.complete()) {
      return {};
    }
    std::vector<svg::SVGElement> candidates;
    for (const svg::SVGElement& element : repointed_) {
      for (const GradientUser& user : index_.referencesFrom(element)) {
        if (isDropped(user)) {
          candidates.push_back(user.gradient);
        }
      }
    }
    std::vector<svg::SVGElement> removed;
    while (!candidates.empty()) {
      const svg::SVGElement gradient = candidates.back();
      candidates.pop_back();
      if (std::find(removed.begin(), removed.end(), gradient) != removed.end() ||
          !losesLastUser(gradient, removed)) {
        continue;
      }
      removed.push_back(gradient);
      // The removed gradient's own template loses the `href` user it provided.
      const PaintServerUsageIndex::TemplateChain chain = index_.templateChain(gradient);
      if (chain.gradients.size() > 1u) {
        candidates.push_back(chain.gradients[1]);
      }
    }
    return removed;
  }

  [[nodiscard]] bool losesLastUser(const svg::SVGElement& gradient,
                                   const std::vector<svg::SVGElement>& removed) const {
    if (index_.pinned(gradient)) {
      return false;
    }
    const std::vector<GradientUser> users = index_.directUsersOf(gradient);
    return !users.empty() && std::all_of(users.begin(), users.end(), [&](const GradientUser& user) {
      return isDropped(user) ||
             std::find(removed.begin(), removed.end(), user.element) != removed.end();
    });
  }

  EditorApp& app_;
  svg::SVGDocument& document_;
  /// Held for the session. Analysis reads elements and computes stop styles, and copies create
  /// elements, so under ConcurrentDom the session needs write access; taking it up front waits for
  /// other threads instead of upgrading a read scope, which fails while another thread reads.
  svg::DocumentWriteAccess access_;
  std::string before_;
  PaintServerUsageIndex index_;
  PaintEditTarget target_;
  PaintEditTargetMembers members_;
  TargetPaint paint_;
  std::vector<svg::SVGElement> repointed_;
  std::unordered_set<Entity> repointedEntities_;
  std::optional<std::set<std::string>> documentIds_;
  std::set<std::string> allocatedIds_;
  std::optional<svg::SVGElement> defs_;
  std::optional<RuleNames> ruleNames_;
  bool queued_ = false;
};

/// A gradient edit: which snapshots it applies to, and the commands it queues for each.
struct GradientEdit {
  std::string label;                                     ///< Undo label.
  std::function<bool(const GradientSnapshot&)> accepts;  ///< Whether the edit applies at all.
  /// Whether the edit would change the gradient; unchanged gradients are neither copied nor
  /// written. Absent means always.
  std::function<bool(const GradientSnapshot&)> changes;
  std::function<void(PaintEditSession&, const WritableGradient&)> apply;  ///< Queue the edit.
  bool writesTransform = false;  ///< Whether \ref apply writes the gradient transform.
};

/// Whether \p edit cannot be applied faithfully to \p plan: a copy cannot carry animations, and
/// an `!important` rule overrides any transform written.
bool BlocksEdit(const GradientEdit& edit, const GradientPlan& plan) {
  return (plan.needsCopy && plan.animated) ||
         (edit.writesTransform && plan.snapshot.importantTransform);
}

/// Whether \p app can start a paint edit: a document is loaded and no earlier edit is still
/// waiting to be applied, since analysis reads the applied document.
bool CanStartEdit(EditorApp& app) {
  return app.hasDocument() && !app.document().hasPendingMutations();
}

PaintEditTarget SelectionTarget(EditorApp& app, PaintProperty property) {
  return PaintEditTarget{.elements = app.selectedElements(), .property = property};
}

/// Run \p edit on every gradient the target shows that accepts it, copying shared gradients
/// first. Nothing is queued unless at least one gradient accepts the edit.
PaintEditResult EditTargetGradients(EditorApp& app, PaintEditTarget target,
                                    const GradientEdit& edit) {
  if (!CanStartEdit(app) || target.elements.empty()) {
    return PaintEditResult::InvalidRequest;
  }
  PaintEditSession session(app, std::move(target));
  if (session.paint().kind == PaintKind::ReadOnly) {
    return PaintEditResult::ReadOnly;
  }
  std::vector<GradientPlan> plans = session.planGradients();
  std::erase_if(plans, [&edit](const GradientPlan& plan) { return !edit.accepts(plan.snapshot); });
  if (plans.empty()) {
    return PaintEditResult::InvalidRequest;
  }
  if (edit.changes) {
    std::erase_if(plans,
                  [&edit](const GradientPlan& plan) { return !edit.changes(plan.snapshot); });
  }
  if (std::any_of(plans.begin(), plans.end(),
                  [&edit](const GradientPlan& plan) { return BlocksEdit(edit, plan); })) {
    return PaintEditResult::ReadOnly;
  }
  for (const GradientPlan& plan : plans) {
    edit.apply(session, session.makeWritable(plan));
  }
  return session.finish(edit.label);
}

PaintEditResult EditSelectionGradients(EditorApp& app, PaintProperty property,
                                       const GradientEdit& edit) {
  return EditTargetGradients(app, SelectionTarget(app, property), edit);
}

/// Stop that should follow stop \p index after it moves to \p offset, or \c std::nullopt when it
/// should be last.
std::optional<std::size_t> FollowingStop(std::span<const StopValues> values, std::size_t index,
                                         double offset) {
  for (std::size_t i = 0; i < values.size(); ++i) {
    if (i != index && values[i].offset > offset) {
      return i;
    }
  }
  return std::nullopt;
}

void ApplyMoveStop(PaintEditSession& session, const WritableGradient& writable, std::size_t index,
                   double offset) {
  session.setAttribute(writable.stops[index], "offset", FormatOffset(offset));
  const std::optional<std::size_t> following =
      FollowingStop(writable.snapshot.stopValues, index, offset);
  const bool alreadyPlaced =
      following.has_value() ? *following == index + 1 : index + 1 == writable.stops.size();
  if (!alreadyPlaced) {
    std::optional<svg::SVGElement> reference;
    if (following.has_value()) {
      reference = writable.stops[*following];
    }
    session.apply(
        EditorCommand::InsertElementCommand(writable.gradient, writable.stops[index], reference));
  }
}

void ApplyAddStop(PaintEditSession& session, const WritableGradient& writable, double offset) {
  const StopValues sampled = SampleStops(writable.snapshot.stopValues, offset);
  svg::SVGDocument& document = session.app().document().document();
  svg::SVGElement stop = svg::SVGStopElement::Create(document);
  for (const auto& [name, value] :
       StopAttributes(offset, sampled.color, sampled.opacity, session.newStopTarget())) {
    stop.setAttribute(name, value);
  }
  std::optional<svg::SVGElement> reference;
  const std::span<const StopValues> values = writable.snapshot.stopValues;
  for (std::size_t i = 0; i < values.size(); ++i) {
    if (values[i].offset > offset) {
      reference = writable.stops[i];
      break;
    }
  }
  session.apply(EditorCommand::InsertElementCommand(writable.gradient, stop, reference));
}

void ApplyReverse(PaintEditSession& session, const WritableGradient& writable) {
  const std::vector<StopValues>& values = writable.snapshot.stopValues;
  for (std::size_t i = 0; i < writable.stops.size(); ++i) {
    session.setAttribute(writable.stops[i], "offset", FormatOffset(1.0 - values[i].offset));
  }
  // Moving each stop in turn to the front reverses their order.
  for (std::size_t i = 1; i < writable.stops.size(); ++i) {
    session.apply(EditorCommand::InsertElementCommand(writable.gradient, writable.stops[i],
                                                      writable.stops[i - 1]));
  }
}

void WriteGradientTransform(PaintEditSession& session, const WritableGradient& writable,
                            const Transform2d& userFromGradient) {
  if (writable.snapshot.cssTransform) {
    session.writeInlineTransform(writable.gradient, userFromGradient);
    return;
  }
  const RcString value =
      serializeTransformForWriteback(writable.snapshot.gradientTransformSource, userFromGradient);
  if (value.empty()) {
    session.removeAttribute(writable.gradient, "gradientTransform");
  } else {
    session.setAttribute(writable.gradient, "gradientTransform",
                         std::string(std::string_view(value)));
  }
}

/// Gradient transform that keeps an `objectBoundingBox` gradient attached when the element's local
/// coordinates are mapped by \p newLocalFromOldLocal.
std::optional<Transform2d> RemappedBoundingBoxTransform(const GradientSnapshot& snapshot,
                                                        const svg::SVGElement& element,
                                                        const Transform2d& newLocalFromOldLocal) {
  const std::optional<Box2d> oldBounds = LocalPaintBounds(element);
  if (!oldBounds.has_value() || oldBounds->isEmpty()) {
    return std::nullopt;
  }
  const Box2d newBounds = newLocalFromOldLocal.transformBox(*oldBounds);
  if (newBounds.isEmpty()) {
    return std::nullopt;
  }
  const Transform2d oldLocalFromUnit =
      Transform2d::Scale(oldBounds->size()) * Transform2d::Translate(oldBounds->topLeft);
  const Transform2d newLocalFromUnit =
      Transform2d::Scale(newBounds.size()) * Transform2d::Translate(newBounds.topLeft);
  return snapshot.userFromGradient * oldLocalFromUnit * newLocalFromOldLocal *
         newLocalFromUnit.inverse();
}

bool IsLinear(const GradientSnapshot& snapshot) {
  return snapshot.type == svg::ElementType::LinearGradient;
}

bool IsRadial(const GradientSnapshot& snapshot) {
  return snapshot.type == svg::ElementType::RadialGradient;
}

PaintEditResult SetSolidOrNone(PaintEditSession& session, PaintKind kind) {
  for (const ElementPaint& element : session.paint().elements) {
    if (element.kind == kind) {
      continue;
    }
    if (kind == PaintKind::None) {
      session.repoint(element.element, "none");
      continue;
    }
    css::RGBA color(0, 0, 0, 0xFF);
    if (element.gradient.has_value()) {
      const GradientSnapshot snapshot = session.snapshot(*element.gradient);
      if (!snapshot.stopValues.empty()) {
        const StopValues& first = snapshot.stopValues.front();
        color = css::RGBA(first.color.r, first.color.g, first.color.b,
                          static_cast<std::uint8_t>(std::lround(EffectiveOpacity(first) * 255.0)));
      }
    }
    session.repoint(element.element, color.toHexString());
  }
  return session.finish(kind == PaintKind::None ? "Remove paint" : "Set solid paint");
}

PaintEditResult SetGradientPaint(PaintEditSession& session, PaintKind kind) {
  for (const ElementPaint& element : session.paint().elements) {
    if (element.kind != kind) {
      session.insertNewGradient(element, kind);
    }
  }
  return session.finish("Set gradient paint");
}

bool RadialGeometryChanges(const GradientSnapshot& snapshot,
                           const RadialGradientGeometry& geometry) {
  const std::array<std::pair<std::string_view, std::string>, 3> values{{
      {"cx", FormatNumber(geometry.center.x)},
      {"cy", FormatNumber(geometry.center.y)},
      {"r", FormatNumber(std::max(0.0, geometry.radius))},
  }};
  if (ChangesAttributes(snapshot.attributes, values)) {
    return true;
  }
  if (!geometry.focal.has_value()) {
    return HasAttribute(snapshot.attributes, "fx") || HasAttribute(snapshot.attributes, "fy");
  }
  const std::array<std::pair<std::string_view, std::string>, 2> focal{{
      {"fx", FormatNumber(geometry.focal->x)},
      {"fy", FormatNumber(geometry.focal->y)},
  }};
  return ChangesAttributes(snapshot.attributes, focal);
}

bool IsSettablePaintKind(PaintKind kind) {
  return kind == PaintKind::None || kind == PaintKind::Solid || kind == PaintKind::LinearGradient ||
         kind == PaintKind::RadialGradient;
}

/// \p length as a number in a gradient's own units, or \c std::nullopt when it depends on the
/// viewport or on fonts.
std::optional<double> GradientUnitValue(const Lengthd& length, svg::GradientUnits units) {
  if (length.hasMathExpr()) {
    return std::nullopt;
  }
  if (length.unit == Lengthd::Unit::None || length.unit == Lengthd::Unit::Px) {
    return length.value;
  }
  if (length.unit == Lengthd::Unit::Percent && units == svg::GradientUnits::ObjectBoundingBox) {
    return length.value / 100.0;
  }
  return std::nullopt;
}

/// Effective value of geometry length \p name: the first gradient of \p chain of the same kind
/// whose value the engine accepted, else \p fallback, as a number in \p units.
template <typename Gradient, std::size_t N>
std::optional<double> EffectiveLength(
    std::span<const svg::SVGElement> chain,
    const std::array<std::pair<std::string_view, LengthAccessor<Gradient>>, N>& accessors,
    std::string_view name, const Lengthd& fallback, svg::GradientUnits units) {
  for (const svg::SVGElement& gradient : chain) {
    const std::optional<Gradient> typed = gradient.tryCast<Gradient>();
    if (!typed.has_value()) {
      continue;
    }
    for (const auto& [accessorName, accessor] : accessors) {
      if (accessorName != name) {
        continue;
      }
      if (const std::optional<Lengthd> value = ((*typed).*accessor)()) {
        return GradientUnitValue(*value, units);
      }
    }
  }
  return GradientUnitValue(fallback, units);
}

/// Linear endpoints of \p chain in its own units, when all four are plain numbers.
std::optional<std::pair<Vector2d, Vector2d>> LinearEndpoints(std::span<const svg::SVGElement> chain,
                                                             svg::GradientUnits units) {
  const Lengthd zero(0.0, Lengthd::Unit::Percent);
  const Lengthd full(100.0, Lengthd::Unit::Percent);
  const auto length = [&](std::string_view name, const Lengthd& fallback) {
    return EffectiveLength(chain, kLinearLengths, name, fallback, units);
  };
  const std::optional<double> x1 = length("x1", zero);
  const std::optional<double> y1 = length("y1", zero);
  const std::optional<double> x2 = length("x2", full);
  const std::optional<double> y2 = length("y2", zero);
  if (!x1 || !y1 || !x2 || !y2) {
    return std::nullopt;
  }
  return std::make_pair(Vector2d(*x1, *y1), Vector2d(*x2, *y2));
}

/// Whether a gradient of \p chain sets `fx` or `fy` to a value the engine accepted.
bool SetsFocalPoint(std::span<const svg::SVGElement> chain) {
  return std::any_of(chain.begin(), chain.end(), [](const svg::SVGElement& gradient) {
    return SetsValidLength(gradient, kRadialLengths, "fx") ||
           SetsValidLength(gradient, kRadialLengths, "fy");
  });
}

/// Radial geometry of \p chain in its own units, when every length is a plain number.
std::optional<RadialGradientGeometry> RadialGeometry(std::span<const svg::SVGElement> chain,
                                                     svg::GradientUnits units) {
  const Lengthd half(50.0, Lengthd::Unit::Percent);
  const auto length = [&](std::string_view name, const Lengthd& fallback) {
    return EffectiveLength(chain, kRadialLengths, name, fallback, units);
  };
  const std::optional<double> cx = length("cx", half);
  const std::optional<double> cy = length("cy", half);
  const std::optional<double> r = length("r", half);
  if (!cx || !cy || !r) {
    return std::nullopt;
  }
  RadialGradientGeometry geometry{.center = Vector2d(*cx, *cy), .radius = *r};
  if (SetsFocalPoint(chain)) {
    const std::optional<double> fx = length("fx", Lengthd(*cx, Lengthd::Unit::None));
    const std::optional<double> fy = length("fy", Lengthd(*cy, Lengthd::Unit::None));
    if (!fx || !fy) {
      return std::nullopt;
    }
    geometry.focal = Vector2d(*fx, *fy);
  }
  return geometry;
}

/// \p chain's gradient as it renders.
GradientDescription DescribeGradient(const PaintServerUsageIndex::TemplateChain& chain) {
  const GradientSnapshot snapshot = SnapshotGradient(chain);
  GradientDescription description{.gradient = snapshot.gradient,
                                  .radial = snapshot.type == svg::ElementType::RadialGradient,
                                  .units = snapshot.units};
  if (const auto source = TemplateDefining(chain.gradients, "spreadMethod", snapshot.type,
                                           /*requireSameType=*/false)) {
    description.spreadMethod = source->cast<svg::SVGGradientElement>().spreadMethod();
  }
  for (std::size_t i = 0; i < snapshot.stopValues.size(); ++i) {
    const StopValues& values = snapshot.stopValues[i];
    description.stops.push_back(
        {.element = snapshot.stops[i],
         .offset = values.offset,
         .color = css::RGBA(values.color.r, values.color.g, values.color.b, values.colorAlpha),
         .opacity = values.opacity});
  }
  std::vector<svg::SVGElement> sameKind;
  std::copy_if(chain.gradients.begin(), chain.gradients.end(), std::back_inserter(sameKind),
               [&snapshot](const svg::SVGElement& link) { return link.type() == snapshot.type; });
  if (description.radial) {
    description.radialGeometry = RadialGeometry(sameKind, snapshot.units);
  } else {
    description.linearEndpoints = LinearEndpoints(sameKind, snapshot.units);
  }
  return description;
}

/// Whether \p element blocks a local copy: it is read-only for a reason a copy cannot remove.
bool BlocksLocalCopy(const ElementPaint& element) {
  return element.kind == PaintKind::ReadOnly && !IsLocallyCopyable(element);
}

}  // namespace

bool IsLocallyCopyable(const ElementPaint& element) {
  return element.kind == PaintKind::ReadOnly && element.gradient.has_value() &&
         (element.readOnlyReason == PaintReadOnlyReason::UsersUnknown ||
          element.readOnlyReason == PaintReadOnlyReason::ExternalReference);
}

std::optional<css::Color> ParseAuthoredColor(std::string_view value) {
  auto parsed = css::parser::ColorParser::ParseString(value);
  if (parsed.hasError() || !parsed.hasResult()) {
    return std::nullopt;
  }
  return parsed.result();
}

std::ostream& operator<<(std::ostream& os, PaintEditResult result) {
  switch (result) {
    case PaintEditResult::Applied: return os << "Applied";
    case PaintEditResult::NoChange: return os << "NoChange";
    case PaintEditResult::ReadOnly: return os << "ReadOnly";
    case PaintEditResult::InvalidRequest: return os << "InvalidRequest";
  }
  return os << "PaintEditResult(" << static_cast<int>(result) << ")";
}

TargetPaint ClassifySelectionPaint(EditorApp& app, PaintProperty property) {
  if (!app.hasDocument()) {
    return TargetPaint{};
  }
  // Write access, not read: computing stop styles writes, and upgrading a read scope fails while
  // another thread reads.
  const svg::DocumentWriteAccess access = app.document().document().writeAccess();
  const PaintServerUsageIndex index(app.document().document());
  return ClassifyTargetPaint(index, SelectionTarget(app, property));
}

SelectionPaintDescription DescribeSelectionPaint(EditorApp& app, PaintProperty property) {
  if (!app.hasDocument()) {
    return SelectionPaintDescription{};
  }
  // Write access, not read: computing stop styles writes, and upgrading a read scope fails while
  // another thread reads.
  const svg::DocumentWriteAccess access = app.document().document().writeAccess();
  const PaintServerUsageIndex index(app.document().document());
  SelectionPaintDescription description{
      .paint = ClassifyTargetPaint(index, SelectionTarget(app, property)),
      .canAllocateIds = index.complete()};
  if (!description.paint.elements.empty() &&
      description.paint.elements.front().gradient.has_value()) {
    description.gradient =
        DescribeGradient(index.templateChain(*description.paint.elements.front().gradient));
  }
  return description;
}

/**
 * Whether \p session's target may switch to \p kind. Solid and none only repoint the target
 * elements, so unknown users of their current gradients do not block them; nothing is deleted
 * while users are unknown. A new gradient needs an id that an unseen reference may name.
 */
bool AllowsPaintType(const PaintEditSession& session, PaintKind kind) {
  const TargetPaint& paint = session.paint();
  if (kind == PaintKind::None || kind == PaintKind::Solid) {
    return std::all_of(paint.elements.begin(), paint.elements.end(),
                       [](const ElementPaint& element) {
                         return element.kind != PaintKind::ReadOnly ||
                                element.readOnlyReason == PaintReadOnlyReason::UsersUnknown;
                       });
  }
  return paint.kind != PaintKind::ReadOnly && session.usersKnown();
}

PaintEditResult SetPaintType(EditorApp& app, PaintProperty property, PaintKind kind) {
  if (!IsSettablePaintKind(kind) || !CanStartEdit(app) || !app.hasSelection()) {
    return PaintEditResult::InvalidRequest;
  }
  PaintEditSession session(app, SelectionTarget(app, property));
  if (!AllowsPaintType(session, kind)) {
    return PaintEditResult::ReadOnly;
  }
  if (kind == PaintKind::None || kind == PaintKind::Solid) {
    return SetSolidOrNone(session, kind);
  }
  return SetGradientPaint(session, kind);
}

PaintEditResult AddGradientStop(EditorApp& app, PaintProperty property, double offset) {
  const double clamped = std::clamp(offset, 0.0, 1.0);
  return EditSelectionGradients(
      app, property,
      GradientEdit{.label = "Add gradient stop",
                   .accepts = [](const GradientSnapshot&) { return true; },
                   .apply =
                       [clamped](PaintEditSession& session, const WritableGradient& writable) {
                         ApplyAddStop(session, writable, clamped);
                       }});
}

PaintEditResult MoveGradientStop(EditorApp& app, PaintProperty property, std::size_t index,
                                 double offset) {
  const double clamped = std::clamp(offset, 0.0, 1.0);
  return EditSelectionGradients(
      app, property,
      GradientEdit{
          .label = "Move gradient stop",
          .accepts =
              [index](const GradientSnapshot& snapshot) { return index < snapshot.stops.size(); },
          .changes =
              [index, clamped](const GradientSnapshot& snapshot) {
                // Snapshot offsets are short decimals; compare the value as it would be written.
                return snapshot.stopValues[index].offset !=
                       ShortestDecimal(static_cast<float>(clamped));
              },
          .apply =
              [index, clamped](PaintEditSession& session, const WritableGradient& writable) {
                ApplyMoveStop(session, writable, index, clamped);
              }});
}

PaintEditResult RemoveGradientStop(EditorApp& app, PaintProperty property, std::size_t index) {
  return EditSelectionGradients(
      app, property,
      GradientEdit{.label = "Remove gradient stop",
                   .accepts =
                       [index](const GradientSnapshot& snapshot) {
                         return index < snapshot.stops.size() && snapshot.stops.size() > 2u;
                       },
                   .apply =
                       [index](PaintEditSession& session, const WritableGradient& writable) {
                         session.apply(EditorCommand::DeleteElementCommand(writable.stops[index]));
                       }});
}

PaintEditResult SetGradientStopColor(EditorApp& app, PaintProperty property, std::size_t index,
                                     css::RGBA color) {
  const std::string value = OpaqueHex(color);
  return EditSelectionGradients(
      app, property,
      GradientEdit{
          .label = "Change gradient stop color",
          .accepts =
              [index](const GradientSnapshot& snapshot) { return index < snapshot.stops.size(); },
          .changes =
              [index, value](const GradientSnapshot& snapshot) {
                const StopValues& stop = snapshot.stopValues[index];
                return OpaqueHex(stop.color) != value || stop.colorAlpha != 0xFF;
              },
          .apply =
              [index, value](PaintEditSession& session, const WritableGradient& writable) {
                session.writeStopProperty(writable.snapshot.stops[index], writable.stops[index],
                                          "stop-color", value);
              }});
}

PaintEditResult SetGradientStopOpacity(EditorApp& app, PaintProperty property, std::size_t index,
                                       double opacity) {
  const std::string value = FormatNumber(std::clamp(opacity, 0.0, 1.0));
  return EditSelectionGradients(
      app, property,
      GradientEdit{
          .label = "Change gradient stop opacity",
          .accepts =
              [index](const GradientSnapshot& snapshot) { return index < snapshot.stops.size(); },
          .changes =
              [index, value](const GradientSnapshot& snapshot) {
                return FormatNumber(snapshot.stopValues[index].opacity) != value;
              },
          .apply =
              [index, value](PaintEditSession& session, const WritableGradient& writable) {
                session.writeStopProperty(writable.snapshot.stops[index], writable.stops[index],
                                          "stop-opacity", value);
              }});
}

PaintEditResult ReverseGradient(EditorApp& app, PaintProperty property) {
  return EditSelectionGradients(
      app, property,
      GradientEdit{
          .label = "Reverse gradient",
          .accepts = [](const GradientSnapshot& snapshot) { return !snapshot.stops.empty(); },
          .apply = ApplyReverse});
}

PaintEditResult SetLinearGradientEndpoints(EditorApp& app, PaintProperty property,
                                           const Vector2d& start, const Vector2d& end) {
  const std::array<std::pair<std::string_view, std::string>, 4> values{{
      {"x1", FormatNumber(start.x)},
      {"y1", FormatNumber(start.y)},
      {"x2", FormatNumber(end.x)},
      {"y2", FormatNumber(end.y)},
  }};
  return EditSelectionGradients(
      app, property,
      GradientEdit{.label = "Move gradient endpoints",
                   .accepts = IsLinear,
                   .changes =
                       [values](const GradientSnapshot& snapshot) {
                         return ChangesAttributes(snapshot.attributes, values);
                       },
                   .apply =
                       [values](PaintEditSession& session, const WritableGradient& writable) {
                         for (const auto& [name, value] : values) {
                           session.setAttribute(writable.gradient, name, value);
                         }
                       }});
}

PaintEditResult SetRadialGradientGeometry(EditorApp& app, PaintProperty property,
                                          const RadialGradientGeometry& geometry) {
  return EditSelectionGradients(
      app, property,
      GradientEdit{
          .label = "Change radial gradient",
          .accepts = IsRadial,
          .changes =
              [geometry](const GradientSnapshot& snapshot) {
                return RadialGeometryChanges(snapshot, geometry);
              },
          .apply =
              [geometry](PaintEditSession& session, const WritableGradient& writable) {
                session.setAttribute(writable.gradient, "cx", FormatNumber(geometry.center.x));
                session.setAttribute(writable.gradient, "cy", FormatNumber(geometry.center.y));
                session.setAttribute(writable.gradient, "r",
                                     FormatNumber(std::max(0.0, geometry.radius)));
                if (geometry.focal.has_value()) {
                  session.setAttribute(writable.gradient, "fx", FormatNumber(geometry.focal->x));
                  session.setAttribute(writable.gradient, "fy", FormatNumber(geometry.focal->y));
                } else {
                  session.removeAttribute(writable.gradient, "fx");
                  session.removeAttribute(writable.gradient, "fy");
                }
              }});
}

PaintEditResult SetGradientTransform(EditorApp& app, PaintProperty property,
                                     const Transform2d& userFromGradient) {
  return EditSelectionGradients(
      app, property,
      GradientEdit{
          .label = "Transform gradient",
          .accepts = [](const GradientSnapshot&) { return true; },
          .changes =
              [userFromGradient](const GradientSnapshot& snapshot) {
                return !(snapshot.userFromGradient == userFromGradient);
              },
          .apply =
              [userFromGradient](PaintEditSession& session, const WritableGradient& writable) {
                WriteGradientTransform(session, writable, userFromGradient);
              },
          .writesTransform = true});
}

PaintEditResult SetGradientSpreadMethod(EditorApp& app, PaintProperty property,
                                        svg::GradientSpreadMethod spreadMethod) {
  const std::string value(SpreadMethodName(spreadMethod));
  return EditSelectionGradients(
      app, property,
      GradientEdit{
          .label = "Change gradient spread",
          .accepts = [](const GradientSnapshot&) { return true; },
          .changes =
              [value](const GradientSnapshot& snapshot) {
                return AttributeValue(snapshot.attributes, "spreadMethod").value_or("pad") != value;
              },
          .apply =
              [value](PaintEditSession& session, const WritableGradient& writable) {
                session.setAttribute(writable.gradient, "spreadMethod", value);
              }});
}

PaintEditResult MakeLocalGradientCopy(EditorApp& app, PaintProperty property) {
  if (!CanStartEdit(app) || !app.hasSelection()) {
    return PaintEditResult::InvalidRequest;
  }
  PaintEditSession session(app, SelectionTarget(app, property));
  const std::vector<ElementPaint>& elements = session.paint().elements;
  // A copy needs a new id, which a rule the users query cannot see may already name.
  if (!session.usersKnown() || std::any_of(elements.begin(), elements.end(), BlocksLocalCopy)) {
    return PaintEditResult::ReadOnly;
  }
  std::unordered_set<Entity> copyable;
  for (const ElementPaint& element : elements) {
    if (IsLocallyCopyable(element)) {
      copyable.insert(element.element.entity());
    }
  }
  std::vector<GradientPlan> plans = session.planGradients();
  std::erase_if(plans, [&copyable](const GradientPlan& plan) {
    return !copyable.contains(plan.elements.front().entity());
  });
  if (plans.empty()) {
    return PaintEditResult::InvalidRequest;
  }
  if (std::any_of(plans.begin(), plans.end(),
                  [](const GradientPlan& plan) { return plan.animated; })) {
    return PaintEditResult::ReadOnly;
  }
  for (GradientPlan& plan : plans) {
    plan.needsCopy = true;
    (void)session.makeWritable(plan);
  }
  return session.finish("Make local copy");
}

PaintEditResult RemapGradientForElement(EditorApp& app, const svg::SVGElement& element,
                                        PaintProperty property,
                                        const Transform2d& newLocalFromOldLocal) {
  // Checked here so that pending edits are not mistaken below for an element without a gradient.
  // Only a shape's own geometry defines the box an `objectBoundingBox` gradient follows.
  if (!CanStartEdit(app) || !element.isa<svg::SVGGeometryElement>()) {
    return PaintEditResult::InvalidRequest;
  }
  const auto remapped = [element, newLocalFromOldLocal](
                            const GradientSnapshot& snapshot) -> std::optional<Transform2d> {
    if (snapshot.units == svg::GradientUnits::UserSpaceOnUse) {
      return snapshot.userFromGradient * newLocalFromOldLocal;
    }
    return RemappedBoundingBoxTransform(snapshot, element, newLocalFromOldLocal);
  };
  const PaintEditResult result = EditTargetGradients(
      app, PaintEditTarget{.elements = {element}, .property = property},
      GradientEdit{.label = "Remap gradient",
                   .accepts =
                       [remapped](const GradientSnapshot& snapshot) {
                         return remapped(snapshot).has_value();
                       },
                   .changes =
                       [remapped](const GradientSnapshot& snapshot) {
                         return !(*remapped(snapshot) == snapshot.userFromGradient);
                       },
                   .apply =
                       [remapped](PaintEditSession& session, const WritableGradient& writable) {
                         WriteGradientTransform(session, writable, *remapped(writable.snapshot));
                       },
                   .writesTransform = true});
  // An element without a gradient paint has nothing to keep attached.
  return result == PaintEditResult::InvalidRequest && app.hasDocument() ? PaintEditResult::NoChange
                                                                        : result;
}

}  // namespace donner::editor
