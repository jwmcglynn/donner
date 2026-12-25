#pragma once
/// @file

#include <optional>
#include <vector>

#include "donner/base/DomError.h"
#include "donner/base/Expected.h"
#include "donner/svg/SVGFilterInputAttributes.h"
#include "donner/svg/core/FilterEdgeMode.h"

namespace donner::svg {

/**
 * @page xml_feConvolveMatrix &lt;feConvolveMatrix&gt;
 *
 * `<feConvolveMatrix>` applies a **convolution kernel** to the input image. It's the
 * general-purpose primitive behind blur, sharpen, edge detection, emboss, and countless other
 * image-processing effects. You give it a small grid of numbers (the *kernel*), and each
 * output pixel is computed as a weighted sum of the input pixel and its neighbours using those
 * numbers.
 *
 * If you've used an image editor's "custom filter" or "convolution" dialog, this is the same
 * math. Changing the kernel changes the effect - the same primitive produces wildly different
 * results depending on the numbers you feed it.
 *
 * - DOM object: SVGFEConvolveMatrixElement
 * - SVG2 spec: https://www.w3.org/TR/filter-effects/#feConvolveMatrixElement
 *
 * ## How convolution works
 *
 * Imagine sliding the kernel grid over every pixel of the input image. For each position:
 *
 * 1. Multiply each kernel number by the corresponding neighbour pixel's value.
 * 2. Sum all of those products.
 * 3. Divide by `divisor`.
 * 4. Add `bias`.
 * 5. Write the result to the output pixel.
 *
 * That's it. The art is in choosing the kernel: a 3×3 kernel of all 1/9 averages a
 * neighbourhood (blur); a kernel with a large positive centre and small negative neighbours
 * amplifies local differences (sharpen); a kernel that subtracts opposite neighbours highlights
 * intensity gradients (edge detect).
 *
 * ## Default divisor
 *
 * If you omit the `divisor` attribute, the effective divisor is the **sum of the kernel values**,
 * or `1` when that sum is zero. A Laplacian-style edge-detect kernel like
 * `0 -1 0 / -1 4 -1 / 0 -1 0` therefore works without an explicit divisor.
 *
 * Setting `divisor="1"` explicitly can make the intended normalization clear. A `bias` of `0.5`
 * is useful for edge-detect / emboss kernels so negative results are remapped into the visible
 * [0, 1] range instead of being clamped to black.
 *
 * ## Example 1: box blur
 *
 * All nine cells are `1`, and `divisor="9"` turns the sum back into an average. Each output
 * pixel becomes the average of its 3×3 neighbourhood, producing a mild uniform blur:
 *
 * \htmlonly
 * <svg width="340" height="160" viewBox="0 0 340 160" style="background-color: white" font-family="sans-serif" font-size="12">
 *   <defs>
 *     <filter id="xml_feConv_box">
 *       <feConvolveMatrix order="3" divisor="9" kernelMatrix="1 1 1 1 1 1 1 1 1"/>
 *     </filter>
 *   </defs>
 *   <g transform="translate(10,10)">
 *     <rect width="90" height="90" fill="none" stroke="#888"/>
 *     <g font-size="14" text-anchor="middle" fill="#333">
 *       <text x="15" y="22">1</text><text x="45" y="22">1</text><text x="75" y="22">1</text>
 *       <text x="15" y="52">1</text><text x="45" y="52">1</text><text x="75" y="52">1</text>
 *       <text x="15" y="82">1</text><text x="45" y="82">1</text><text x="75" y="82">1</text>
 *     </g>
 *     <line x1="30" y1="0" x2="30" y2="90" stroke="#ccc"/>
 *     <line x1="60" y1="0" x2="60" y2="90" stroke="#ccc"/>
 *     <line x1="0" y1="30" x2="90" y2="30" stroke="#ccc"/>
 *     <line x1="0" y1="60" x2="90" y2="60" stroke="#ccc"/>
 *     <text x="45" y="108" text-anchor="middle" fill="#444">divisor=9</text>
 *   </g>
 *   <text x="140" y="30" font-size="14" font-weight="bold" fill="steelblue">Text</text>
 *   <text x="140" y="48" fill="#666">original</text>
 *   <text x="220" y="30" font-size="14" font-weight="bold" fill="steelblue" filter="url(#xml_feConv_box)">Text</text>
 *   <text x="220" y="48" fill="#666">box blur</text>
 * </svg>
 * \endhtmlonly
 *
 * ```xml
 * <feConvolveMatrix order="3" divisor="9"
 *                   kernelMatrix="1 1 1
 *                                 1 1 1
 *                                 1 1 1" />
 * ```
 *
 * ## Example 2: sharpen
 *
 * The centre weight is `5` and the four neighbours are `-1`, summing to `1`. Because the
 * centre outweighs the (negative) average of the neighbours, the pixel is pulled further from
 * the local average, exaggerating edges. Set `divisor="1"`:
 *
 * \htmlonly
 * <svg width="340" height="160" viewBox="0 0 340 160" style="background-color: white" font-family="sans-serif" font-size="12">
 *   <defs>
 *     <filter id="xml_feConv_sharp">
 *       <feConvolveMatrix order="3" divisor="1" kernelMatrix="0 -1 0 -1 5 -1 0 -1 0"/>
 *     </filter>
 *   </defs>
 *   <g transform="translate(10,10)">
 *     <rect width="90" height="90" fill="none" stroke="#888"/>
 *     <g font-size="14" text-anchor="middle" fill="#333">
 *       <text x="15" y="22">0</text><text x="45" y="22">-1</text><text x="75" y="22">0</text>
 *       <text x="15" y="52">-1</text><text x="45" y="52">5</text><text x="75" y="52">-1</text>
 *       <text x="15" y="82">0</text><text x="45" y="82">-1</text><text x="75" y="82">0</text>
 *     </g>
 *     <line x1="30" y1="0" x2="30" y2="90" stroke="#ccc"/>
 *     <line x1="60" y1="0" x2="60" y2="90" stroke="#ccc"/>
 *     <line x1="0" y1="30" x2="90" y2="30" stroke="#ccc"/>
 *     <line x1="0" y1="60" x2="90" y2="60" stroke="#ccc"/>
 *     <text x="45" y="108" text-anchor="middle" fill="#444">divisor=1</text>
 *   </g>
 *   <text x="140" y="30" font-size="14" font-weight="bold" fill="steelblue">Text</text>
 *   <text x="140" y="48" fill="#666">original</text>
 *   <text x="220" y="30" font-size="14" font-weight="bold" fill="steelblue" filter="url(#xml_feConv_sharp)">Text</text>
 *   <text x="220" y="48" fill="#666">sharpened</text>
 * </svg>
 * \endhtmlonly
 *
 * ```xml
 * <feConvolveMatrix order="3" divisor="1"
 *                   kernelMatrix="0 -1 0
 *                                -1  5 -1
 *                                 0 -1 0" />
 * ```
 *
 * ## Example 3: edge detect (Laplacian)
 *
 * The kernel sums to `0`, so flat regions produce zero and only rapid changes in intensity
 * (edges) produce non-zero output. The omitted-divisor fallback would also use `1`; this example
 * sets `divisor="1"` explicitly and uses `bias="0.5"` to re-centre negative responses into the
 * visible range:
 *
 * \htmlonly
 * <svg width="340" height="160" viewBox="0 0 340 160" style="background-color: white" font-family="sans-serif" font-size="12">
 *   <defs>
 *     <filter id="xml_feConv_edge">
 *       <feConvolveMatrix order="3" divisor="1" bias="0.5" kernelMatrix="0 -1 0 -1 4 -1 0 -1 0"/>
 *     </filter>
 *   </defs>
 *   <g transform="translate(10,10)">
 *     <rect width="90" height="90" fill="none" stroke="#888"/>
 *     <g font-size="14" text-anchor="middle" fill="#333">
 *       <text x="15" y="22">0</text><text x="45" y="22">-1</text><text x="75" y="22">0</text>
 *       <text x="15" y="52">-1</text><text x="45" y="52">4</text><text x="75" y="52">-1</text>
 *       <text x="15" y="82">0</text><text x="45" y="82">-1</text><text x="75" y="82">0</text>
 *     </g>
 *     <line x1="30" y1="0" x2="30" y2="90" stroke="#ccc"/>
 *     <line x1="60" y1="0" x2="60" y2="90" stroke="#ccc"/>
 *     <line x1="0" y1="30" x2="90" y2="30" stroke="#ccc"/>
 *     <line x1="0" y1="60" x2="90" y2="60" stroke="#ccc"/>
 *     <text x="45" y="108" text-anchor="middle" fill="#444">divisor=1, bias=0.5</text>
 *   </g>
 *   <text x="140" y="30" font-size="14" font-weight="bold" fill="steelblue">Text</text>
 *   <text x="140" y="48" fill="#666">original</text>
 *   <text x="220" y="30" font-size="14" font-weight="bold" fill="steelblue" filter="url(#xml_feConv_edge)">Text</text>
 *   <text x="220" y="48" fill="#666">edges</text>
 * </svg>
 * \endhtmlonly
 *
 * ```xml
 * <feConvolveMatrix order="3" divisor="1" bias="0.5"
 *                   kernelMatrix="0 -1 0
 *                                -1  4 -1
 *                                 0 -1 0" />
 * ```
 *
 * ## Example 4: emboss
 *
 * An asymmetric kernel lights one diagonal and darkens the other, simulating a raised surface
 * lit from the lower-right. This kernel sums to `1`, so the default divisor is also `1`; the
 * example states it explicitly and uses `bias="0.5"` to keep negative responses visible:
 *
 * \htmlonly
 * <svg width="340" height="160" viewBox="0 0 340 160" style="background-color: white" font-family="sans-serif" font-size="12">
 *   <defs>
 *     <filter id="xml_feConv_emboss">
 *       <feConvolveMatrix order="3" divisor="1" bias="0.5" kernelMatrix="-2 -1 0 -1 1 1 0 1 2"/>
 *     </filter>
 *   </defs>
 *   <g transform="translate(10,10)">
 *     <rect width="90" height="90" fill="none" stroke="#888"/>
 *     <g font-size="14" text-anchor="middle" fill="#333">
 *       <text x="15" y="22">-2</text><text x="45" y="22">-1</text><text x="75" y="22">0</text>
 *       <text x="15" y="52">-1</text><text x="45" y="52">1</text><text x="75" y="52">1</text>
 *       <text x="15" y="82">0</text><text x="45" y="82">1</text><text x="75" y="82">2</text>
 *     </g>
 *     <line x1="30" y1="0" x2="30" y2="90" stroke="#ccc"/>
 *     <line x1="60" y1="0" x2="60" y2="90" stroke="#ccc"/>
 *     <line x1="0" y1="30" x2="90" y2="30" stroke="#ccc"/>
 *     <line x1="0" y1="60" x2="90" y2="60" stroke="#ccc"/>
 *     <text x="45" y="108" text-anchor="middle" fill="#444">divisor=1, bias=0.5</text>
 *   </g>
 *   <text x="140" y="30" font-size="14" font-weight="bold" fill="steelblue">Text</text>
 *   <text x="140" y="48" fill="#666">original</text>
 *   <text x="220" y="30" font-size="14" font-weight="bold" fill="steelblue" filter="url(#xml_feConv_emboss)">Text</text>
 *   <text x="220" y="48" fill="#666">embossed</text>
 * </svg>
 * \endhtmlonly
 *
 * ```xml
 * <feConvolveMatrix order="3" divisor="1" bias="0.5"
 *                   kernelMatrix="-2 -1 0
 *                                 -1  1 1
 *                                  0  1 2" />
 * ```
 *
 * ## Attributes
 *
 * | Attribute       | Default                  | Description |
 * | --------------: | :----------------------: | :---------- |
 * | `order`         | `3`                      | Size of the kernel matrix. One or two integers (`N` or `cols rows`). A `3` means a 3×3 kernel. |
 * | `kernelMatrix`  | (required)               | `order.x * order.y` numbers, row-major. Whitespace- or comma-separated. |
 * | `divisor`       | sum, or `1` if sum is `0` | Final sum is divided by this value. |
 * | `bias`          | `0`                      | Added to the result after division. Use `0.5` for edge-detect / emboss kernels so negative responses map into the visible range. |
 * | `targetX`       | `floor(order.x / 2)`     | Which column of the kernel aligns with the output pixel. |
 * | `targetY`       | `floor(order.y / 2)`     | Which row of the kernel aligns with the output pixel. |
 * | `edgeMode`         | `duplicate`              | How pixels outside the input are sampled: `duplicate` (extend edge pixels), `wrap` (tile), or `none` (treat as transparent black). |
 * | `kernelUnitLength` | 1 raster pixel           | Distance in `primitiveUnits` between adjacent kernel cells (`dx` or `dx dy`). Non-positive values use the 1-pixel default. |
 * | `preserveAlpha`    | `false`                  | If `true`, the alpha channel is copied through unchanged and convolution only affects RGB. |
 *
 * Inherits standard filter primitive attributes (`in`, `result`, `x`, `y`, `width`, `height`)
 * from \ref donner::svg::SVGFilterPrimitiveStandardAttributes.
 */

/**
 * DOM object for a \ref xml_feConvolveMatrix element.
 *
 * Applies a matrix convolution filter to the input image, enabling effects such as blurring,
 * edge detection, sharpening, embossing, and beveling.
 */
class SVGFEConvolveMatrixElement : public SVGFilterKernelInput {
  friend class details::ElementFactory;

protected:
  /// Create an SVGFEConvolveMatrixElement wrapper from an entity.
  explicit SVGFEConvolveMatrixElement(EntityHandle handle) : SVGFilterKernelInput(handle) {}

  /**
   * Internal constructor to create the element on an existing \ref Entity.
   *
   * @param handle Entity handle.
   */
  static SVGFEConvolveMatrixElement CreateOn(EntityHandle handle);

public:
  /// Element type.
  static constexpr ElementType Type = ElementType::FeConvolveMatrix;
  /// XML tag name, \ref xml_feConvolveMatrix.
  static constexpr std::string_view Tag{"feConvolveMatrix"};

  /**
   * Get the number of columns in the kernel, the first number in the authored value of the `order`
   * attribute. Returns the initial value 3 if the attribute is missing or is invalid.
   *
   * The largest supported order is 64. The filter does not render with a larger one, which reads as
   * the initial value.
   */
  int orderX() const;

  /**
   * Get the number of rows in the kernel, the second number in the authored value of the `order`
   * attribute. This is the same as \ref orderX if there is no valid second number.
   */
  int orderY() const;

  /**
   * Set the size of the kernel. This writes the `order` attribute, and does not edit the document's
   * source text.
   *
   * @param valueX Number of columns, from 1 to 64.
   * @param valueY Number of rows, from 1 to 64.
   */
  void setOrder(int valueX, int valueY);

  /**
   * Get the kernel in row order, the authored value of the `kernelMatrix` attribute. The list ends
   * before the first item that is not a number, and is empty if the attribute is missing.
   *
   * A valid kernel has \ref orderX times \ref orderY numbers.
   *
   * A value that alone exceeds the document's limit for parsed values, \ref
   * parser::SVGParser::Options::maximumParsedPayloadSize, is not parsed. By default that is about 1
   * MiB of text. \ref getAttribute still returns the text.
   *
   * @return The numbers. `OperationError` if the value exceeds the document's limit, never a
   *   shortened list.
   */
  [[nodiscard]] Expected<std::vector<double>, DomError> kernelMatrix() const;

  /**
   * Set the kernel. This writes the `kernelMatrix` attribute, and does not edit the document's
   * source text.
   *
   * @param value \ref orderX times \ref orderY numbers, in row order.
   * @return `TypeError` if a number is NaN or infinite, since an attribute cannot represent it, or
   *   `OperationError` if the written value exceeds the document's limit, see \ref kernelMatrix.
   *   The attribute is then unchanged.
   */
  Expected<void, DomError> setKernelMatrix(const std::vector<double>& value);

  /**
   * Get the number that divides the result of the kernel, the authored value of the `divisor`
   * attribute. Returns \c std::nullopt if the attribute is missing or does not start with a number.
   * The divisor is then the sum of the kernel, or 1 if the sum is 0.
   */
  std::optional<double> divisor() const;

  /**
   * Set the number that divides the result of the kernel. This writes the `divisor` attribute, and
   * does not edit the document's source text. A NaN or infinite value is ignored, since an
   * attribute cannot represent it.
   *
   * @param value Divisor, which must be finite. Pass \c std::nullopt to remove the attribute.
   */
  void setDivisor(std::optional<double> value);

  /**
   * Get the offset that is added to the result after the division, the authored value of the `bias`
   * attribute. Returns the initial value 0 if the attribute is missing or does not start with a
   * number.
   */
  double bias() const;

  /**
   * Set the offset that is added to the result after the division. This writes the `bias`
   * attribute, and does not edit the document's source text. A NaN or infinite value is ignored,
   * since an attribute cannot represent it.
   *
   * @param value Offset, which must be finite.
   */
  void setBias(double value);

  /**
   * Get the column of the kernel that is placed over the output pixel, starting at 0, the authored
   * value of the `targetX` attribute. Returns \c std::nullopt if the attribute is missing or does
   * not start with a number. The target is then the center, \ref orderX divided by 2 and rounded
   * down.
   */
  std::optional<int> targetX() const;

  /**
   * Set the column of the kernel that is placed over the output pixel. This writes the `targetX`
   * attribute, and does not edit the document's source text.
   *
   * @param value Index from 0 to \ref orderX - 1. Pass \c std::nullopt to remove the attribute.
   */
  void setTargetX(std::optional<int> value);

  /**
   * Get the row of the kernel that is placed over the output pixel, starting at 0, the authored
   * value of the `targetY` attribute. Returns \c std::nullopt if the attribute is missing or does
   * not start with a number. The target is then the center, \ref orderY divided by 2 and rounded
   * down.
   */
  std::optional<int> targetY() const;

  /**
   * Set the row of the kernel that is placed over the output pixel. This writes the `targetY`
   * attribute, and does not edit the document's source text.
   *
   * @param value Index from 0 to \ref orderY - 1. Pass \c std::nullopt to remove the attribute.
   */
  void setTargetY(std::optional<int> value);

  /**
   * Get how the input extends past its edges, the authored value of the `edgeMode` attribute.
   * Returns the initial value, \ref FilterEdgeMode::Duplicate, if the attribute is missing or is
   * not one of the keywords.
   */
  FilterEdgeMode edgeMode() const;

  /**
   * Set how the input extends past its edges. This writes the `edgeMode` attribute, and does not
   * edit the document's source text.
   *
   * @param value Edge mode.
   */
  void setEdgeMode(FilterEdgeMode value);

  /**
   * Return true if the kernel only applies to the color channels, the authored value of the
   * `preserveAlpha` attribute. Returns the initial value false unless the attribute is `true`.
   */
  bool preserveAlpha() const;

  /**
   * Set whether the kernel only applies to the color channels. This writes the `preserveAlpha`
   * attribute, and does not edit the document's source text.
   *
   * @param value True to copy the alpha channel from the input.
   */
  void setPreserveAlpha(bool value);
};

}  // namespace donner::svg
