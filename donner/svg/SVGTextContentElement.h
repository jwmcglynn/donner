#pragma once
/// @file

#include <cstddef>
#include <optional>
#include <vector>

#include "donner/base/Box.h"
#include "donner/base/DomError.h"
#include "donner/base/Expected.h"
#include "donner/base/Length.h"
#include "donner/base/Path.h"
#include "donner/base/RcString.h"
#include "donner/base/Vector2.h"
#include "donner/svg/SVGGraphicsElement.h"
#include "donner/svg/core/LengthAdjust.h"

namespace donner::svg {

/**
 * A single placed glyph outline paired with the element that painted it.
 *
 * `source` is the text-content element (`<text>`, `<tspan>`, `<a>`, or `<textPath>`) whose
 * computed style (fill, stroke, opacity, paint-server reference, currentColor, ...) colors this
 * glyph. Callers that must preserve per-span paint - such as "Convert Text to Outlines" - resolve
 * paint from `source.getComputedStyle()` rather than from the text root's attributes alone.
 */
struct TextGlyphOutline {
  Path path;          ///< Glyph outline in text-element local coordinates.
  SVGElement source;  ///< Text-content element whose computed style paints this glyph.
  /// Index of the text run that placed the glyph, counted from 0 in layout order. A run is one
  /// contiguous piece of character data of one `<text>` or `<tspan>`, painted with that
  /// element's computed style; the renderer paints a run's fill glyph by glyph and its stroke one
  /// text chunk at a time.
  std::size_t run = 0;
  /// Whether a text chunk of the glyph's run starts at this glyph.
  bool startsTextChunk = false;
};

/**
 * Base class for elements that support rendering child text content.
 *
 * This class matches the behavior of the IDL interface `SVGTextContentElement`.
 * It inherits from \ref SVGGraphicsElement, but is not directly instantiable.
 *
 * \see https://www.w3.org/TR/SVG2/text.html#InterfaceSVGTextContentElement
 */
class SVGTextContentElement : public SVGGraphicsElement {
  friend class parser::SVGParserImpl;

protected:
  /**
   * Inheriting constructor to be called by derived classes. \ref SVGTextContentElement cannot
   * be instantiated directly.
   *
   * @param handle The handle to the underlying entity.
   */
  explicit SVGTextContentElement(EntityHandle handle);

  /**
   * Return glyph outlines for this text subtree, in local coordinates.
   */
  std::vector<Path> computedGlyphPaths() const;

  /**
   * Return glyph outlines with their painting source elements for this text
   * subtree, in local coordinates. See \ref donner::svg::TextGlyphOutline.
   */
  std::vector<TextGlyphOutline> computedGlyphOutlines() const;

  /**
   * Return the ink bounds for this text subtree, in local coordinates.
   */
  Box2d computedInkBounds() const;

  /**
   * Return the text object bounding box for this text subtree, in local coordinates.
   */
  Box2d computedObjectBoundingBox() const;

public:
  /// Returns true if the given element type can be cast to \ref SVGTextContentElement.
  static constexpr bool IsBaseOf(ElementType type) {
    return type == ElementType::A || type == ElementType::Text || type == ElementType::TextPath ||
           type == ElementType::TSpan;
  }

  /**
   * Returns the textLength attribute (the author's intended length for the text).
   *
   * \see https://www.w3.org/TR/SVG2/text.html#TextElementTextLengthAttribute
   */
  std::optional<Lengthd> textLength() const;

  /**
   * Sets the textLength attribute, which indicates the author-computed total length for the text
   * layout.
   *
   * @param value Length value.
   */
  void setTextLength(std::optional<Lengthd> value);

  /**
   * Returns the lengthAdjust attribute, which controls how the text is stretched or spaced to fit
   * the textLength.
   *
   * \see https://www.w3.org/TR/SVG2/text.html#TextElementLengthAdjustAttribute
   */
  LengthAdjust lengthAdjust() const;

  /**
   * Controls how the text is stretched or spaced to fit the \ref textLength.
   *
   * @param value Adjustment mode, defaults to \ref LengthAdjust::Spacing.
   */
  void setLengthAdjust(LengthAdjust value);

  /**
   * Returns the total number of addressable characters in the element.
   *
   * Character indices used by the methods below count UTF-16 code units, as the SVG DOM text
   * methods require: a code point above U+FFFF, such as most emoji, is two characters, and a
   * combining mark is its own character. Characters that share one typographic character (a
   * surrogate pair, a base letter and its combining marks, or a ligature) report the geometry of
   * that typographic character.
   *
   * \see https://www.w3.org/TR/SVG2/text.html#__svg__SVGTextContentElement__getNumberOfChars
   */
  long getNumberOfChars() const;

  /**
   * Computes the total advance distance for all glyphs.
   * \see https://www.w3.org/TR/SVG2/text.html#__svg__SVGTextContentElement__getComputedTextLength
   */
  double getComputedTextLength() const;

  /**
   * Computes the advance distance for a substring of text.
   * The substring is defined by the character positions [charnum, charnum + nchars); a range that
   * extends past the last character is clamped to it.
   * \see https://www.w3.org/TR/SVG2/text.html#__svg__SVGTextContentElement__getSubStringLength
   *
   * @param charnum Index of the first addressable character in the substring.
   * @param nchars Number of characters in the substring.
   * @return The advance distance, or `IndexSizeError` if \p charnum is not less than
   *   \ref getNumberOfChars.
   */
  Expected<double, DomError> getSubStringLength(std::size_t charnum, std::size_t nchars) const;

  /**
   * Returns the start position (in user space) of the glyphs
   * corresponding to the given character index.
   * \see https://www.w3.org/TR/SVG2/text.html#__svg__SVGTextContentElement__getStartPositionOfChar
   *
   * @param charnum Index of the addressable character.
   * @return The start position, or `IndexSizeError` if \p charnum is not less than
   *   \ref getNumberOfChars.
   */
  Expected<Vector2d, DomError> getStartPositionOfChar(std::size_t charnum) const;

  /**
   * Returns the end position (in user space) of the glyphs
   * corresponding to the given character index.
   * \see https://www.w3.org/TR/SVG2/text.html#__svg__SVGTextContentElement__getEndPositionOfChar
   *
   * @param charnum Index of the addressable character.
   * @return The end position, or `IndexSizeError` if \p charnum is not less than
   *   \ref getNumberOfChars.
   */
  Expected<Vector2d, DomError> getEndPositionOfChar(std::size_t charnum) const;

  /**
   * Returns the bounding box of the glyph cell for the specified character,
   * in the element's coordinate space.
   * \see https://www.w3.org/TR/SVG2/text.html#__svg__SVGTextContentElement__getExtentOfChar
   *
   * @param charnum Index of the addressable character.
   * @return The glyph cell, or `IndexSizeError` if \p charnum is not less than
   *   \ref getNumberOfChars.
   */
  Expected<Box2d, DomError> getExtentOfChar(std::size_t charnum) const;

  /**
   * Returns the rotation applied to the glyphs corresponding to the
   * given character index, in degrees.
   * \see https://www.w3.org/TR/SVG2/text.html#__svg__SVGTextContentElement__getRotationOfChar
   *
   * @param charnum Index of the addressable character.
   * @return The rotation in degrees, or `IndexSizeError` if \p charnum is not less than
   *   \ref getNumberOfChars.
   */
  Expected<double, DomError> getRotationOfChar(std::size_t charnum) const;

  /**
   * Given a point in the element's coordinate space, returns which character
   * is rendered at that point. Returns -1 if none.
   * \see https://www.w3.org/TR/SVG2/text.html#__svg__SVGTextContentElement__getCharNumAtPosition
   *
   * @param point Point in the element's coordinate space.
   */
  long getCharNumAtPosition(const Vector2d& point) const;

  /**
   * Checks the arguments of the DOM's `selectSubString`. Donner has no text selection yet, so a
   * valid call has no effect.
   * \see https://www.w3.org/TR/SVG2/text.html#__svg__SVGTextContentElement__selectSubString
   *
   * @param charnum Index of the first character to select.
   * @param nchars Number of characters to select.
   * @return `IndexSizeError` if \p charnum or `charnum + nchars` is not less than
   *   \ref getNumberOfChars. Following SVG 2, this includes a range that ends with the last
   *   character, unlike in \ref getSubStringLength.
   */
  Expected<void, DomError> selectSubString(std::size_t charnum, std::size_t nchars);

  /**
   * Invalidate cached text layout for the text root containing this element.
   * Called when any text property that affects layout changes.
   */
  void invalidateTextGeometry();

  /**
   * Append text after this element's current text and child elements.
   *
   * This does not change the source text or the XML tree. After the element was inserted into the
   * source, also without text, or was read again after a source edit, the appended text is lost if
   * the element is removed and inserted once more.
   *
   * If the element was inserted through the XML API together with text, the appended text is
   * already lost when the element is first written to the source.
   *
   * @param text Text content to append.
   */
  void appendText(std::string_view text);

  /**
   * Replace this element's direct text content with @p text, discarding any
   * existing direct text and intervening text chunks.
   *
   * This does not modify the source text; for a source-backed edit, use
   * \ref SVGDocument::setElementTextContent. Text nodes that the XML tree has for this element are
   * removed from the tree, and changing them afterwards has no effect on this element.
   *
   * If the element is removed and inserted again, the source gets the text that was changed last,
   * here or in the XML tree. The later change replaces the text as a whole.
   *
   * @param text New text content.
   */
  void setTextContent(std::string_view text);

  /**
   * Make sure that there is a direct-text chunk after the last child element.
   *
   * Inserting a child element already does this, so \ref appendText does not need a call to it.
   */
  void advanceTextChunk();

  /**
   * Get the raw text content concatenated from all direct child text nodes. Text inside child
   * elements such as `<tspan>` is not included.
   *
   * @return Text content string.
   */
  RcString textContent() const;
};

}  // namespace donner::svg
