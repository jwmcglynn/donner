#include "donner/svg/ElementType.h"

#include "donner/base/Utils.h"

namespace donner::svg {

std::ostream& operator<<(std::ostream& os, ElementType type) {
  switch (type) {
    case ElementType::A: return os << "A";
    case ElementType::Animate: return os << "Animate";
    case ElementType::AnimateMotion: return os << "AnimateMotion";
    case ElementType::MPath: return os << "MPath";
    case ElementType::AnimateTransform: return os << "AnimateTransform";
    case ElementType::Circle: return os << "Circle";
    case ElementType::ClipPath: return os << "ClipPath";
    case ElementType::Defs: return os << "Defs";
    case ElementType::Desc: return os << "Desc";
    case ElementType::Ellipse: return os << "Ellipse";
    case ElementType::FeBlend: return os << "FeBlend";
    case ElementType::FeColorMatrix: return os << "FeColorMatrix";
    case ElementType::FeComponentTransfer: return os << "FeComponentTransfer";
    case ElementType::FeComposite: return os << "FeComposite";
    case ElementType::FeConvolveMatrix: return os << "FeConvolveMatrix";
    case ElementType::FeDiffuseLighting: return os << "FeDiffuseLighting";
    case ElementType::FeDisplacementMap: return os << "FeDisplacementMap";
    case ElementType::FeDistantLight: return os << "FeDistantLight";
    case ElementType::FeDropShadow: return os << "FeDropShadow";
    case ElementType::FeFlood: return os << "FeFlood";
    case ElementType::FeFuncA: return os << "FeFuncA";
    case ElementType::FeFuncB: return os << "FeFuncB";
    case ElementType::FeFuncG: return os << "FeFuncG";
    case ElementType::FeFuncR: return os << "FeFuncR";
    case ElementType::FeGaussianBlur: return os << "FeGaussianBlur";
    case ElementType::FeImage: return os << "FeImage";
    case ElementType::FeMerge: return os << "FeMerge";
    case ElementType::FeMergeNode: return os << "FeMergeNode";
    case ElementType::FeMorphology: return os << "FeMorphology";
    case ElementType::FeOffset: return os << "FeOffset";
    case ElementType::FePointLight: return os << "FePointLight";
    case ElementType::FeSpecularLighting: return os << "FeSpecularLighting";
    case ElementType::FeSpotLight: return os << "FeSpotLight";
    case ElementType::FeTile: return os << "FeTile";
    case ElementType::FeTurbulence: return os << "FeTurbulence";
    case ElementType::Filter: return os << "Filter";
    case ElementType::ForeignObject: return os << "ForeignObject";
    case ElementType::G: return os << "G";
    case ElementType::Image: return os << "Image";
    case ElementType::Line: return os << "Line";
    case ElementType::LinearGradient: return os << "LinearGradient";
    case ElementType::Marker: return os << "Marker";
    case ElementType::Mask: return os << "Mask";
    case ElementType::Metadata: return os << "Metadata";
    case ElementType::Path: return os << "Path";
    case ElementType::Pattern: return os << "Pattern";
    case ElementType::Polygon: return os << "Polygon";
    case ElementType::Polyline: return os << "Polyline";
    case ElementType::RadialGradient: return os << "RadialGradient";
    case ElementType::Rect: return os << "Rect";
    case ElementType::Set: return os << "Set";
    case ElementType::Stop: return os << "Stop";
    case ElementType::Style: return os << "Style";
    case ElementType::SVG: return os << "SVG";
    case ElementType::Switch: return os << "Switch";
    case ElementType::Symbol: return os << "Symbol";
    case ElementType::Text: return os << "Text";
    case ElementType::TextPath: return os << "TextPath";
    case ElementType::Title: return os << "Title";
    case ElementType::TSpan: return os << "TSpan";
    case ElementType::Unknown: return os << "Unknown";
    case ElementType::Use: return os << "Use";
    case ElementType::View: return os << "View";
  }

  UTILS_UNREACHABLE();
}
}  // namespace donner::svg
