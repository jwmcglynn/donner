#pragma once
/// @file

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <ostream>

namespace donner::svg {

/**
 * SVG element types, corresponds to each XML element name, such as \ref xml_circle, \ref xml_svg,
 * \ref xml_rect, etc.
 */
enum class ElementType : uint8_t {
  A,                    //!< \ref xml_a
  Animate,              //!< \ref xml_animate, value animation element.
  AnimateMotion,        //!< \ref xml_animateMotion, motion animation.
  AnimateTransform,     //!< \ref xml_animateTransform, transform animation element.
  Circle,               //!< \ref xml_circle
  ClipPath,             //!< \ref xml_clipPath
  Defs,                 //!< \ref xml_defs
  Desc,                 //!< \ref xml_desc
  Ellipse,              //!< \ref xml_ellipse
  FeBlend,              //!< \ref xml_feBlend
  FeColorMatrix,        //!< \ref xml_feColorMatrix
  FeComponentTransfer,  //!< \ref xml_feComponentTransfer
  FeComposite,          //!< \ref xml_feComposite
  FeConvolveMatrix,     //!< \ref xml_feConvolveMatrix
  FeDiffuseLighting,    //!< \ref xml_feDiffuseLighting
  FeDisplacementMap,    //!< \ref xml_feDisplacementMap
  FeDistantLight,       //!< \ref xml_feDistantLight
  FeDropShadow,         //!< \ref xml_feDropShadow
  FeFlood,              //!< \ref xml_feFlood
  FeFuncA,              //!< \ref xml_feFuncA
  FeFuncB,              //!< \ref xml_feFuncB
  FeFuncG,              //!< \ref xml_feFuncG
  FeFuncR,              //!< \ref xml_feFuncR
  FeGaussianBlur,       //!< \ref xml_feGaussianBlur
  FeImage,              //!< \ref xml_feImage
  FeMerge,              //!< \ref xml_feMerge
  FeMergeNode,          //!< \ref xml_feMergeNode
  FeMorphology,         //!< \ref xml_feMorphology
  FeOffset,             //!< \ref xml_feOffset
  FePointLight,         //!< \ref xml_fePointLight
  FeSpecularLighting,   //!< \ref xml_feSpecularLighting
  FeSpotLight,          //!< \ref xml_feSpotLight
  FeTile,               //!< \ref xml_feTile
  FeTurbulence,         //!< \ref xml_feTurbulence
  Filter,               //!< \ref xml_filter
  ForeignObject,        //!< \ref xml_foreignObject
  G,                    //!< \ref xml_g
  Image,                //!< \ref xml_image
  Line,                 //!< \ref xml_line
  LinearGradient,       //!< \ref xml_linearGradient
  Marker,               //!< \ref xml_marker
  Mask,                 //!< \ref xml_mask
  MPath,                //!< \ref xml_mpath, motion path reference.
  Metadata,             //!< \ref xml_metadata
  Path,                 //!< \ref xml_path
  Pattern,              //!< \ref xml_pattern
  Polygon,              //!< \ref xml_polygon
  Polyline,             //!< \ref xml_polyline
  RadialGradient,       //!< \ref xml_radialGradient
  Rect,                 //!< \ref xml_rect
  Set,                  //!< \ref xml_set, discrete animation element.
  Stop,                 //!< \ref xml_stop, for gradient stops.
  Style,                //!< \ref xml_style
  SVG,                  //!< \ref xml_svg, SVG root element.
  Switch,               //!< \ref xml_switch
  Symbol,               //!< \ref xml_symbol
  Text,                 //!< \ref xml_text
  TextPath,             //!< \ref xml_textPath
  Title,                //!< \ref xml_title
  TSpan,                //!< \ref xml_tspan
  Unknown,              //!< For unknown elements.
  Use,                  //!< \ref xml_use
  View,                 //!< \ref xml_view
};

/**
 * Number of distinct \ref ElementType values, for sizing arrays indexed by element type.
 *
 * Derived from \ref ElementType::View being the last enumerator. Adding an enumerator after it
 * requires updating this expression; callers that size a table with it should static_assert that
 * the element types they index with fit, so the mismatch is caught at compile time rather than
 * silently truncating the table.
 */
inline constexpr size_t kElementTypeCount = static_cast<size_t>(ElementType::View) + 1;

/// Ostream output operator for \ref ElementType, outputs the element name.
std::ostream& operator<<(std::ostream& os, ElementType type);

/**
 * Whether \p type is a filter element family member whose own attributes live in typed filter
 * state: \ref xml_filter, each filter primitive, and the light source, transfer function and merge
 * node elements inside them.
 *
 * @param type Element type.
 */
constexpr bool IsFilterElementFamily(ElementType type) {
  constexpr std::array kFilterElementFamily = {
      ElementType::Filter,
      ElementType::FeBlend,
      ElementType::FeColorMatrix,
      ElementType::FeComponentTransfer,
      ElementType::FeComposite,
      ElementType::FeConvolveMatrix,
      ElementType::FeDiffuseLighting,
      ElementType::FeDisplacementMap,
      ElementType::FeDistantLight,
      ElementType::FeDropShadow,
      ElementType::FeFlood,
      ElementType::FeFuncA,
      ElementType::FeFuncB,
      ElementType::FeFuncG,
      ElementType::FeFuncR,
      ElementType::FeGaussianBlur,
      ElementType::FeImage,
      ElementType::FeMerge,
      ElementType::FeMergeNode,
      ElementType::FeMorphology,
      ElementType::FeOffset,
      ElementType::FePointLight,
      ElementType::FeSpecularLighting,
      ElementType::FeSpotLight,
      ElementType::FeTile,
      ElementType::FeTurbulence,
  };
  return std::ranges::find(kFilterElementFamily, type) != kFilterElementFamily.end();
}

}  // namespace donner::svg
