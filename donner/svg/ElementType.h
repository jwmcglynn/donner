#pragma once
/// @file

#include <algorithm>
#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <ostream>
#include <type_traits>
#include <utility>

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
};

/**
 * Number of distinct \ref ElementType values, for sizing arrays indexed by element type.
 *
 * Derived from \ref ElementType::Use being the last enumerator. Adding an enumerator after it
 * requires updating this expression; callers that size a table with it should static_assert that
 * the element types they index with fit, so the mismatch is caught at compile time rather than
 * silently truncating the table.
 */
inline constexpr size_t kElementTypeCount = static_cast<size_t>(ElementType::Use) + 1;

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

namespace details {

/// Calls \p fn with the compile-time constant of the enumerator at \p Index.
template <typename ReturnType, typename FnT, size_t Index>
ReturnType CallWithElementType(FnT& fn) {
  return fn(std::integral_constant<ElementType, static_cast<ElementType>(Index)>());
}

/// Dispatches \p type through a table with one entry per \ref ElementType enumerator.
template <typename ReturnType, typename FnT, size_t... Index>
ReturnType ToConstexprDispatch(ElementType type, FnT& fn, std::index_sequence<Index...>) {
  constexpr std::array<ReturnType (*)(FnT&), sizeof...(Index)> kTable = {
      &CallWithElementType<ReturnType, FnT, Index>...};
  const auto index = static_cast<size_t>(type);
  assert(index < kTable.size() && "ElementType out of range");
  return kTable[index](fn);
}

}  // namespace details

/**
 * Converts a \ref ElementType runtime value to a compile-time value, allowing conditional behavior
 * for different element types with `constexpr`. Takes the runtime value and invokes a function with
 * \c std::integral_constant<ElementType> as a parameter.
 *
 * Example 1:
 * ```
 * SVGElement element = ...;
 * ToConstexpr<void>(element.type(), [&](auto elementType) {
 *   if constexpr (std::is_same_v<elementType(), ElementType::Circle>) {
 *     // Handle circle element.
 *     return ParseCircleAttributes(element);
 *   }
 * }
 * ```
 *
 * Example 2:
 * ```
 * template <ElementType Type>
 * ParseResult<bool> myFunction();
 *
 * ElementType type = element.type();
 * return ToConstexpr<ParseResult<bool>>(type, [&](auto elementType) {
 *    return ParsePresentationAttribute<elementType()>(element, name, value);
 *});
 * ```
 *
 * @tparam ReturnType Return type of the function.
 * @tparam FnT Function type, with signature `ReturnType(std::integral_constant<ElementType>)`.
 * @param type Runtime element type.
 * @param fn Function to call with the compile-time element type, with signature
 *`ReturnType(std::integral_constant<ElementType>)`.
 */
template <typename ReturnType, typename FnT>
ReturnType ToConstexpr(ElementType type, FnT fn) {
  return details::ToConstexprDispatch<ReturnType>(type, fn,
                                                  std::make_index_sequence<kElementTypeCount>());
}

}  // namespace donner::svg
