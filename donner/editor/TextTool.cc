#include "donner/editor/TextTool.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "donner/base/FormatNumber.h"
#include "donner/base/parser/NumberParser.h"
#include "donner/css/CSS.h"
#include "donner/editor/EditorApp.h"
#include "donner/editor/EditorCommand.h"
#include "donner/editor/LockState.h"
#include "donner/editor/SelectionAabb.h"
#include "donner/editor/SelectionTransformHandles.h"
#include "donner/svg/DonnerController.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGElement.h"
#include "donner/svg/SVGGraphicsElement.h"
#include "donner/svg/SVGTSpanElement.h"
#include "donner/svg/SVGTextContentElement.h"
#include "donner/svg/properties/PropertyRegistry.h"

namespace donner::editor {

namespace {

constexpr unsigned char kBold = 1u;
constexpr unsigned char kItalic = 2u;
constexpr unsigned char kUnderline = 4u;

unsigned char StyleFromComputed(const svg::SVGElement& element, unsigned char ancestorStyle) {
  const svg::PropertyRegistry& style = element.getComputedStyle();
  unsigned char result = 0;
  if (style.fontWeight.get().value() >= 600) {
    result |= kBold;
  }
  if (style.fontStyle.get().value() != svg::FontStyle::Normal) {
    result |= kItalic;
  }
  if ((ancestorStyle & kUnderline) != 0 ||
      svg::hasFlag(style.textDecoration.get().value(), svg::TextDecoration::Underline)) {
    result |= kUnderline;
  }
  return result;
}

/// Returns the element the new text should be inserted into: the selected
/// element when it is a compatible container (a `<g>` or the root `<svg>`),
/// otherwise the document's root `<svg>`.
bool CanContainText(const svg::SVGElement& element) {
  switch (element.tryType().value_or(svg::ElementType::Unknown)) {
    case svg::ElementType::G:
    case svg::ElementType::SVG:
    case svg::ElementType::Symbol: return true;
    default: return false;
  }
}

std::optional<svg::SVGElement> ResolveInsertParent(EditorApp& editor) {
  const std::vector<svg::SVGElement>& selection = editor.selectedElements();
  if (selection.size() == 1u && CanContainText(selection.front())) {
    return selection.front();
  }
  if (const auto& scope = editor.editingScope()) {
    return CanContainText(*scope) ? scope : std::nullopt;
  }
  return editor.document().document().svgElement();
}

Transform2d TextInsertionTransform(const EditorApp& editor, const svg::SVGElement& parent) {
  if (!editor.editingScope()) {
    return Transform2d();
  }
  return parent.cast<svg::SVGGraphicsElement>().elementFromWorld() *
         editor.focusedInstanceFromSource();
}

std::string Utf8FromCodepoints(const std::u32string& codepoints) {
  std::string out;
  out.reserve(codepoints.size());
  for (const char32_t cp : codepoints) {
    if (cp < 0x80) {
      out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
      out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
      out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
      out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
      out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
      out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
      out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
  }
  return out;
}

/// True for code points the session accepts from the keyboard queue.
bool IsInsertableCodepoint(char32_t cp) {
  if (cp == U'\n' || cp == U'\r' || cp == U'\t') {
    return false;  // Enter/Tab route through their own handlers.
  }
  return cp >= 0x20 && cp != 0x7F;
}

std::u32string CodepointsFromUtf8(std::string_view utf8) {
  std::u32string out;
  out.reserve(utf8.size());
  std::size_t i = 0;
  while (i < utf8.size()) {
    const unsigned char lead = static_cast<unsigned char>(utf8[i]);
    char32_t cp = 0;
    std::size_t length = 1;
    if (lead < 0x80) {
      cp = lead;
    } else if ((lead & 0xE0) == 0xC0) {
      cp = lead & 0x1F;
      length = 2;
    } else if ((lead & 0xF0) == 0xE0) {
      cp = lead & 0x0F;
      length = 3;
    } else if ((lead & 0xF8) == 0xF0) {
      cp = lead & 0x07;
      length = 4;
    } else {
      ++i;  // Skip a stray continuation byte.
      continue;
    }
    if (i + length > utf8.size()) {
      break;
    }
    bool valid = true;
    for (std::size_t k = 1; k < length; ++k) {
      const unsigned char continuation = static_cast<unsigned char>(utf8[i + k]);
      if ((continuation & 0xC0) != 0x80) {
        valid = false;
        break;
      }
      cp = (cp << 6) | (continuation & 0x3F);
    }
    if (!valid) {
      ++i;
      continue;
    }
    out.push_back(cp);
    i += length;
  }
  return out;
}

/// Parse @p name as a plain SVG number, or nullopt when absent/malformed.
std::optional<double> ParseNumericAttribute(const svg::SVGElement& element, std::string_view name) {
  const std::optional<RcString> value = element.getAttribute(name);
  if (!value.has_value()) {
    return std::nullopt;
  }
  const auto result = ::donner::parser::NumberParser::Parse(std::string_view(*value));
  if (result.hasError()) {
    return std::nullopt;
  }
  return result.result().number;
}

bool IsSupportedInlineStyleDeclaration(const css::Declaration& declaration) {
  const std::string cssText = declaration.toCssText();
  return cssText == "font-weight: bold" || cssText == "font-weight: normal" ||
         cssText == "font-style: italic" || cssText == "font-style: normal" ||
         cssText == "text-decoration: underline" || cssText == "text-decoration: none";
}

bool HasSupportedInlineStyle(const svg::SVGElement& span) {
  const auto value = span.getAttribute("style");
  if (!value.has_value()) {
    return false;
  }
  const std::vector<css::Declaration> declarations =
      css::CSS::ParseStyleAttribute(std::string_view(*value));
  return !declarations.empty() &&
         std::all_of(declarations.begin(), declarations.end(), IsSupportedInlineStyleDeclaration);
}

bool HasSupportedPresentationAttribute(const svg::SVGElement& span, std::string_view name) {
  const auto value = span.getAttribute(name);
  if (!value.has_value()) {
    return false;
  }
  const std::string_view text = *value;
  if (name == "font-weight") {
    return text == "bold" || text == "normal";
  }
  if (name == "font-style") {
    return text == "italic" || text == "normal";
  }
  return text == "underline" || text == "none";
}

bool IsSupportedTspanAttribute(const svg::SVGElement& span,
                               const xml::XMLQualifiedNameRef& attribute) {
  if (!attribute.namespacePrefix.empty()) {
    return false;
  }
  const std::string_view name = attribute.name;
  if (name == "x" || name == "dy" || name == "data-donner-soft-wrap" ||
      name == "data-donner-same-line") {
    return true;
  }
  if (name == "style") {
    return HasSupportedInlineStyle(span);
  }
  if (name == "font-weight" || name == "font-style" || name == "text-decoration") {
    return HasSupportedPresentationAttribute(span, name);
  }
  return false;
}

bool HasSupportedTspanAttributes(const svg::SVGElement& span) {
  for (const xml::XMLQualifiedNameRef& attribute : span.attributes()) {
    if (!IsSupportedTspanAttribute(span, attribute)) {
      return false;
    }
  }
  return true;
}

bool HasMatchingOptionalTspanX(std::optional<double> spanX, std::optional<double> rootX) {
  return !spanX.has_value() || (rootX.has_value() && !(std::abs(*spanX - *rootX) > 1e-6));
}

bool HasSupportedNewLineTspanPosition(std::optional<double> spanX, std::optional<double> spanDy,
                                      std::optional<double> rootX, double lineHeight) {
  return rootX.has_value() && spanX.has_value() && spanDy.has_value() &&
         !(std::abs(*spanX - *rootX) > 1e-6) && !(std::abs(*spanDy - lineHeight) > 1e-6);
}

bool HasSupportedTspanPosition(const svg::SVGElement& span, bool sawTspan,
                               std::optional<double> rootX, double lineHeight) {
  const bool sameLine = span.getAttribute("data-donner-same-line").has_value();
  const bool softWrap = span.getAttribute("data-donner-soft-wrap").has_value();
  const std::optional<double> spanX = ParseNumericAttribute(span, "x");
  const std::optional<double> spanDy = ParseNumericAttribute(span, "dy");
  if (!sawTspan) {
    return !sameLine && !softWrap && !spanDy.has_value() && HasMatchingOptionalTspanX(spanX, rootX);
  }
  if (sameLine) {
    return !softWrap && !spanX.has_value() && !spanDy.has_value();
  }
  return HasSupportedNewLineTspanPosition(spanX, spanDy, rootX, lineHeight);
}

bool CanRebuildExistingText(const svg::SVGTextElement& text) {
  return text.withReadAccess([&text](svg::DocumentReadAccess&, EntityHandle) {
    const std::optional<double> rootX = ParseNumericAttribute(text, "x");
    const double lineHeight =
        ParseNumericAttribute(text, "font-size").value_or(TextTool::kDefaultFontSize) *
        TextTool::kLineHeightFactor;
    bool sawTspan = false;
    std::size_t spanTextSize = 0;
    for (auto child = text.firstChild(); child.has_value(); child = child->nextSibling()) {
      if (child->type() != svg::ElementType::TSpan || child->firstChild().has_value() ||
          !HasSupportedTspanAttributes(*child)) {
        return false;
      }
      if (!HasSupportedTspanPosition(*child, sawTspan, rootX, lineHeight)) {
        return false;
      }
      sawTspan = true;
      spanTextSize += child->textContent().size();
    }
    // Text outside the spans would be lost.
    return !sawTspan || text.textContent().size() == spanTextSize;
  });
}

/// Document-space corners (local TL, TR, BR, BL order) of @p frameLocal
/// mapped through @p documentFromText. An oriented quad: for a rotated text
/// element the corners carry the rotation instead of collapsing to the
/// axis-aligned envelope.
std::array<Vector2d, 4> FrameCornersDoc(const Transform2d& documentFromText,
                                        const Box2d& frameLocal) {
  const std::array<Vector2d, 4> cornersLocal = {
      frameLocal.topLeft, Vector2d(frameLocal.bottomRight.x, frameLocal.topLeft.y),
      frameLocal.bottomRight, Vector2d(frameLocal.topLeft.x, frameLocal.bottomRight.y)};
  std::array<Vector2d, 4> cornersDoc;
  for (std::size_t i = 0; i < cornersLocal.size(); ++i) {
    cornersDoc[i] = documentFromText.transformPosition(cornersLocal[i]);
  }
  return cornersDoc;
}

/// Map a DOM character index (which counts rendered glyphs only) back to a
/// logical caret index into @p content (which also stores '\n' hard breaks).
std::size_t LogicalIndexForDomChar(const std::u32string& content, std::size_t domChar) {
  std::size_t domIndex = 0;
  std::size_t logical = 0;
  for (; logical < content.size(); ++logical) {
    if (content[logical] == U'\n') {
      continue;
    }
    const std::size_t units = content[logical] > 0xFFFF ? 2u : 1u;
    if (domChar < domIndex + units) {
      break;
    }
    domIndex += units;
  }
  return logical;
}

std::size_t DomCharsBeforeLogicalIndex(const std::u32string& content, std::size_t logicalIndex) {
  std::size_t result = 0u;
  for (std::size_t i = 0; i < logicalIndex && i < content.size(); ++i) {
    result += content[i] == U'\n' ? 0u : (content[i] > 0xFFFF ? 2u : 1u);
  }
  return result;
}

struct TextVerticalMetrics {
  double ascent = 0.0;
  double descent = 0.0;
};

struct SelectedLineRange {
  double minX = 0.0;
  double maxX = 0.0;
  double baselineY = 0.0;
  bool initialized = false;
};

class ForwardDomLogicalCursor {
public:
  explicit ForwardDomLogicalCursor(const std::u32string& content) : content_(content) {}

  std::size_t logicalIndex(std::size_t domIndex) {
    while (logicalIndex_ < content_.size()) {
      if (content_[logicalIndex_] == U'\n') {
        ++logicalIndex_;
        continue;
      }
      const std::size_t units = content_[logicalIndex_] > 0xFFFF ? 2u : 1u;
      if (domIndex < logicalDomStart_ + units) {
        break;
      }
      logicalDomStart_ += units;
      ++logicalIndex_;
    }
    return logicalIndex_;
  }

private:
  const std::u32string& content_;
  std::size_t logicalIndex_ = 0u;
  std::size_t logicalDomStart_ = 0u;
};

template <typename PositionFn>
std::vector<Box2d> BuildSelectedLineExtents(const std::u32string& content,
                                            const TextTool::SelectionRange& selection,
                                            std::span<const std::size_t> displayLineByLogicalIndex,
                                            std::size_t lineCount,
                                            const TextVerticalMetrics& verticalMetrics,
                                            std::size_t domCharCount, PositionFn&& positions) {
  std::vector<SelectedLineRange> rangesByLine(lineCount);
  ForwardDomLogicalCursor cursor(content);
  for (std::size_t domIndex = 0; domIndex < domCharCount; ++domIndex) {
    const std::size_t logicalIndex = cursor.logicalIndex(domIndex);
    if (logicalIndex >= content.size() || logicalIndex < selection.start ||
        logicalIndex >= selection.end || logicalIndex >= displayLineByLogicalIndex.size()) {
      continue;
    }
    const auto [start, end] = positions(domIndex);
    SelectedLineRange& range = rangesByLine[displayLineByLogicalIndex[logicalIndex]];
    const double minX = std::min(start.x, end.x);
    const double maxX = std::max(start.x, end.x);
    if (range.initialized) {
      range.minX = std::min(range.minX, minX);
      range.maxX = std::max(range.maxX, maxX);
    } else {
      range = SelectedLineRange{minX, maxX, start.y, true};
    }
  }
  std::vector<Box2d> extents;
  extents.reserve(rangesByLine.size());
  for (const SelectedLineRange& range : rangesByLine) {
    if (range.initialized) {
      extents.emplace_back(Vector2d(range.minX, range.baselineY - verticalMetrics.ascent),
                           Vector2d(range.maxX, range.baselineY + verticalMetrics.descent));
    }
  }
  return extents;
}

/// Resolve a stable ascender-to-descender cell from the text's em-box.
TextVerticalMetrics ResolveTextVerticalMetrics(const svg::SVGTextElement& text,
                                               double fallbackFontSize) {
  return text.withWriteAccess([&text, fallbackFontSize](svg::DocumentWriteAccess&, EntityHandle) {
    TextVerticalMetrics result{fallbackFontSize * 0.9, fallbackFontSize * 0.25};
    const long charCount = text.getNumberOfChars();
    if (charCount <= 0) {
      return result;
    }

    double minBaselineY = text.getStartPositionOfChar(0u).value_or(Vector2d()).y;
    double maxBaselineY = minBaselineY;
    for (long i = 1; i < charCount; ++i) {
      const double baselineY =
          text.getStartPositionOfChar(static_cast<std::size_t>(i)).value_or(Vector2d()).y;
      minBaselineY = std::min(minBaselineY, baselineY);
      maxBaselineY = std::max(maxBaselineY, baselineY);
    }

    const Box2d emBox = text.objectBoundingBox();
    const double ascent = minBaselineY - emBox.topLeft.y;
    const double descent = emBox.bottomRight.y - maxBaselineY;
    if (ascent > 0.0 && descent >= 0.0) {
      result = TextVerticalMetrics{ascent, descent};
    }
    return result;
  });
}

double VisibleLineHeight(
    const std::optional<svg::DonnerController::TextOccurrenceGeometry>& occurrence,
    double fallback) {
  return occurrence && occurrence->lineHeight > 0.0 ? occurrence->lineHeight : fallback;
}

TextVerticalMetrics VisibleVerticalMetrics(
    const std::optional<svg::DonnerController::TextOccurrenceGeometry>& occurrence,
    TextVerticalMetrics fallback) {
  return occurrence && occurrence->ascent > 0.0 && occurrence->descent >= 0.0
             ? TextVerticalMetrics{occurrence->ascent, occurrence->descent}
             : fallback;
}

/// Creation box for a text-box drag release, or nullopt for a click or a
/// degenerate horizontal/vertical drag. Short boxes grow to the minimum
/// height so the first baseline stays inside the frame.
std::optional<Box2d> CreationBoxForDrag(const Vector2d& dragDelta,
                                        const std::optional<Box2d>& dragBox, double tolerance) {
  const bool isBox = std::hypot(dragDelta.x, dragDelta.y) > tolerance && dragBox.has_value() &&
                     dragBox->size().x > tolerance && dragBox->size().y > tolerance;
  if (!isBox) {
    return std::nullopt;
  }
  Box2d box = *dragBox;
  if (box.size().y < TextTool::kMinBoxHeight) {
    box.bottomRight.y = box.topLeft.y + TextTool::kMinBoxHeight;
  }
  return box;
}

std::u32string StripHardBreak(const std::u32string& line) {
  return !line.empty() && line.back() == U'\n' ? line.substr(0, line.size() - 1u) : line;
}

struct OccurrenceCaretCell {
  std::size_t before = 0u;
  std::size_t after = 0u;
  double startX = 0.0;
  double endX = 0.0;
};

struct OccurrenceCaretLine {
  double baselineY = 0.0;
  double minX = 0.0;
  double maxX = 0.0;
  std::vector<OccurrenceCaretCell> cells;
};

std::vector<OccurrenceCaretLine> BuildOccurrenceCaretLines(
    const svg::DonnerController::TextOccurrenceGeometry& occurrence,
    const std::u32string& content) {
  std::vector<OccurrenceCaretLine> lines;
  constexpr double kBaselineYToleranceLocal = 0.25;
  for (std::size_t i = 0; i < occurrence.characters.size(); ++i) {
    const auto& character = occurrence.characters[i];
    const Vector2d start = character.startPosition;
    const Vector2d end = character.endPosition;
    if (lines.empty() || std::abs(start.y - lines.back().baselineY) > kBaselineYToleranceLocal) {
      lines.push_back(OccurrenceCaretLine{.baselineY = start.y,
                                          .minX = std::min(start.x, end.x),
                                          .maxX = std::max(start.x, end.x)});
    }
    OccurrenceCaretLine& line = lines.back();
    line.minX = std::min(line.minX, std::min(start.x, end.x));
    line.maxX = std::max(line.maxX, std::max(start.x, end.x));
    const std::size_t logical = LogicalIndexForDomChar(content, i);
    line.cells.push_back(OccurrenceCaretCell{.before = logical,
                                             .after = std::min(logical + 1u, content.size()),
                                             .startX = start.x,
                                             .endX = end.x});
  }
  return lines;
}

template <typename Fallback>
std::vector<OccurrenceCaretLine> BuildPreferredCaretLines(
    const std::optional<svg::DonnerController::TextOccurrenceGeometry>& occurrence,
    const std::u32string& content, Fallback&& fallback) {
  return occurrence ? BuildOccurrenceCaretLines(*occurrence, content) : fallback();
}

struct OccurrenceCaretChrome {
  double x = 0.0;
  double top = 0.0;
  double bottom = 0.0;
  Box2d frame;
};

struct OccurrenceCaretLocation {
  std::size_t domCharsBefore = 0u;
  bool startsLogicalLine = false;
  bool hasCharacterOnLine = false;
};

OccurrenceCaretLocation ResolveOccurrenceCaretLocation(const std::u32string& content,
                                                       std::size_t caretIndex,
                                                       bool startsDisplayLine) {
  return OccurrenceCaretLocation{
      .domCharsBefore = DomCharsBeforeLogicalIndex(content, caretIndex),
      .startsLogicalLine = startsDisplayLine || (caretIndex > 0u && caretIndex <= content.size() &&
                                                 content[caretIndex - 1u] == U'\n'),
      .hasCharacterOnLine = caretIndex < content.size() && content[caretIndex] != U'\n'};
}

double OccurrenceCaretX(const svg::DonnerController::TextOccurrenceGeometry& occurrence,
                        const OccurrenceCaretLocation& location, double fallback) {
  if (location.startsLogicalLine) {
    return location.hasCharacterOnLine && location.domCharsBefore < occurrence.characters.size()
               ? occurrence.characters[location.domCharsBefore].startPosition.x
               : fallback;
  }
  if (location.domCharsBefore > 0u && location.domCharsBefore <= occurrence.characters.size()) {
    return occurrence.characters[location.domCharsBefore - 1u].endPosition.x;
  }
  return occurrence.characters.empty() ? fallback : occurrence.characters.front().startPosition.x;
}

std::pair<double, double> OccurrenceCaretVerticalBounds(
    const svg::DonnerController::TextOccurrenceGeometry& occurrence,
    const OccurrenceCaretLocation& location, double fallbackTop, double fallbackBottom) {
  if (occurrence.characters.empty() ||
      (location.startsLogicalLine && !location.hasCharacterOnLine)) {
    return {fallbackTop, fallbackBottom};
  }
  const auto& adjacent =
      occurrence.characters[std::min(location.domCharsBefore, occurrence.characters.size() - 1u)];
  return adjacent.hasExtent ? std::pair(adjacent.extent.topLeft.y, adjacent.extent.bottomRight.y)
                            : std::pair(fallbackTop, fallbackBottom);
}

OccurrenceCaretChrome BuildOccurrenceCaretChrome(
    const svg::DonnerController::TextOccurrenceGeometry& occurrence, const std::u32string& content,
    std::size_t caretIndex, bool startsDisplayLine, double fallbackX, double fallbackTop,
    double fallbackBottom) {
  OccurrenceCaretChrome result{fallbackX, fallbackTop, fallbackBottom, occurrence.frame};
  const OccurrenceCaretLocation location =
      ResolveOccurrenceCaretLocation(content, caretIndex, startsDisplayLine);
  result.x = OccurrenceCaretX(occurrence, location, fallbackX);
  const auto [top, bottom] =
      OccurrenceCaretVerticalBounds(occurrence, location, fallbackTop, fallbackBottom);
  result.top = top;
  result.bottom = bottom;
  return result;
}

void ApplyOccurrenceCaretChrome(const std::optional<OccurrenceCaretChrome>& occurrence, double& x,
                                double& top, double& bottom) {
  if (occurrence) {
    x = occurrence->x;
    top = occurrence->top;
    bottom = occurrence->bottom;
  }
}

std::optional<OccurrenceCaretChrome> BuildOptionalOccurrenceCaretChrome(
    const std::optional<svg::DonnerController::TextOccurrenceGeometry>& occurrence,
    const std::u32string& content, std::size_t caretIndex, bool startsDisplayLine, double fallbackX,
    double fallbackTop, double fallbackBottom) {
  return occurrence ? std::make_optional(BuildOccurrenceCaretChrome(
                          *occurrence, content, caretIndex, startsDisplayLine, fallbackX,
                          fallbackTop, fallbackBottom))
                    : std::nullopt;
}

}  // namespace

void TextTool::placeCaretFromPointer(std::size_t index, bool extendSelection) {
  if (extendSelection) {
    if (!selectionAnchorIndex_.has_value()) {
      selectionAnchorIndex_ = caretIndex_;
    }
  } else {
    selectionAnchorIndex_ = index;
  }
  caretIndex_ = index;
  updateActiveStyleFromCaret();
  selectingText_ = true;
  resetCaretBlinkPhase();
}

bool TextTool::handleEditingMouseDown(EditorApp& editor, const Vector2d& documentPoint,
                                      MouseModifiers modifiers) {
  if (!sessionText_.has_value()) {
    return false;
  }
  if (beginFrameGestureAtPoint(documentPoint, modifiers)) {
    return true;
  }
  if (const std::optional<std::size_t> caret = caretIndexAtPoint(documentPoint);
      caret.has_value()) {
    placeCaretFromPointer(*caret, modifiers.shift);
    return true;
  }
  if (const std::optional<Box2d> frameLocal = visibleSessionFrameLocal(); frameLocal.has_value()) {
    const Vector2d localPoint = documentFromText_.inverse().transformPosition(documentPoint);
    if (frameLocal->contains(localPoint)) {
      placeCaretFromPointer(content_.size(), modifiers.shift);
      return true;
    }
  }
  return false;
}

void TextTool::onMouseDown(EditorApp& editor, const Vector2d& documentPoint,
                           MouseModifiers modifiers) {
  if (!editor.document().hasDocument()) {
    cancel();
    return;
  }

  dragToleranceDoc_ = kBoxDragScreenTolerance / std::max(modifiers.pixelsPerDocUnit, 0.000001);

  if (state_ == State::Editing) {
    // Clicks on text and its frame stay in the session; outside clicks commit it.
    if (handleEditingMouseDown(editor, documentPoint, modifiers)) {
      return;
    }
    commit(editor);
  }

  // A click on existing (unlocked) text opens an editing session on it with
  // the caret at the clicked character.
  if (const std::optional<svg::SVGGraphicsElement> hit =
          editor.hitTest(documentPoint, modifiers.pixelsPerDocUnit);
      hit.has_value() && !IsLocked(*hit)) {
    const std::optional<svg::SVGTextElement> hitText = hit->withReadAccess(
        [&hit](svg::DocumentReadAccess&, EntityHandle) -> std::optional<svg::SVGTextElement> {
          return hit->isa<svg::SVGTextElement>()
                     ? std::make_optional(hit->cast<svg::SVGTextElement>())
                     : std::nullopt;
        });
    if (hitText.has_value()) {
      if (!CanRebuildExistingText(*hitText)) {
        editor.setSelection(*hitText);
        return;
      }
      beginEditingSessionForExisting(editor, *hitText, documentPoint);
      selectionAnchorIndex_ = caretIndex_;
      selectingText_ = true;
      return;
    }
  }

  // Empty canvas: start a (potential) box drag. Release decides between box
  // text (drag), point text (double-click), and nothing (plain click).
  state_ = State::DraggingBox;
  dragStartDoc_ = documentPoint;
  dragBoxDoc_.reset();
  pendingDoubleClick_ = modifiers.doubleClick;
}

void TextTool::onMouseMove(EditorApp& editor, const Vector2d& documentPoint, bool buttonHeld) {
  if (frameGesture_ != FrameGesture::None) {
    if (buttonHeld) {
      updateFrameGesture(editor, documentPoint);
    }
    return;
  }

  if (state_ == State::Editing && selectingText_) {
    if (buttonHeld) {
      if (const std::optional<std::size_t> caret =
              caretIndexAtPoint(documentPoint, /*clampToNearestLine=*/true);
          caret.has_value()) {
        caretIndex_ = *caret;
        updateActiveStyleFromCaret();
        resetCaretBlinkPhase();
      }
    }
    return;
  }

  if (state_ != State::DraggingBox || !buttonHeld) {
    return;
  }

  const Vector2d topLeft(std::min(dragStartDoc_.x, documentPoint.x),
                         std::min(dragStartDoc_.y, documentPoint.y));
  const Vector2d bottomRight(std::max(dragStartDoc_.x, documentPoint.x),
                             std::max(dragStartDoc_.y, documentPoint.y));
  dragBoxDoc_ = Box2d(topLeft, bottomRight);
}

void TextTool::onMouseUp(EditorApp& editor, const Vector2d& documentPoint) {
  if (frameGesture_ != FrameGesture::None) {
    if (frameGesture_ == FrameGesture::Resize) {
      // Capture the release position even when the platform did not deliver a
      // final move, then pay the DOM rewrap cost exactly once.
      updateFrameGesture(editor, documentPoint);
      commitFrameResize(editor);
    }
    // Frame gestures end on release; the editing session stays open.
    frameGesture_ = FrameGesture::None;
    return;
  }

  if (state_ == State::Editing && selectingText_) {
    onMouseMove(editor, documentPoint, /*buttonHeld=*/true);
    selectingText_ = false;
    if (selectionAnchorIndex_ == caretIndex_) {
      selectionAnchorIndex_.reset();
    }
    updateActiveStyleFromCaret();
    return;
  }

  if (state_ != State::DraggingBox) {
    return;
  }

  const Vector2d dragDelta = documentPoint - dragStartDoc_;
  const std::optional<Box2d> creationBox =
      CreationBoxForDrag(dragDelta, dragBoxDoc_, dragToleranceDoc_);
  const bool wantsPointText = pendingDoubleClick_;
  pendingDoubleClick_ = false;
  if (creationBox.has_value()) {
    // Box text: the origin is the box's top-left with the first baseline one
    // font-size below the top.
    const Box2d& box = *creationBox;
    beginEditingSession(editor, Vector2d(box.topLeft.x, box.topLeft.y + kDefaultFontSize), box);
  } else if (wantsPointText) {
    // Double-click on empty canvas: the click point is the first baseline
    // origin of new point text.
    beginEditingSession(editor, dragStartDoc_, std::nullopt);
  } else {
    // A plain click on empty canvas creates nothing (it already committed
    // any active session on mouse-down).
    state_ = State::Idle;
  }
  dragBoxDoc_.reset();
}

void TextTool::beginEditingSession(EditorApp& editor, const Vector2d& originDoc,
                                   const std::optional<Box2d>& boxDoc) {
  auto parent = ResolveInsertParent(editor);
  if (!parent) {
    state_ = State::Idle;
    return;
  }
  beginSessionUndo(editor);

  const Transform2d docFromText = TextInsertionTransform(editor, *parent);
  const Transform2d textFromDoc = docFromText.inverse();
  const Vector2d originLocal = textFromDoc.transformPosition(originDoc);
  const auto boxLocal =
      boxDoc ? std::make_optional(textFromDoc.transformBox(*boxDoc)) : std::nullopt;
  svg::SVGDocument& document = editor.document().document();
  svg::SVGTextElement text = svg::SVGTextElement::Create(document);
  text.setAttribute("x", donner::detail::FormatNumberForSVG(originLocal.x));
  text.setAttribute("y", donner::detail::FormatNumberForSVG(originLocal.y));
  text.setAttribute("font-family", std::string(kDefaultFontFamily));
  text.setAttribute("font-size", donner::detail::FormatNumberForSVG(kDefaultFontSize));
  // Fill goes through the style attribute - the same channel the editor's
  // fill-color picker edits - rather than a presentation attribute. New text
  // inherits the current authoring foreground instead of resetting to black.
  const std::string& activeFill = editor.activePaintStyle().fill;
  text.setAttribute("style",
                    "fill: " + (activeFill.empty() ? std::string(kDefaultFill) : activeFill));
  if (boxLocal.has_value()) {
    text.setAttribute("data-donner-text-box-x",
                      donner::detail::FormatNumberForSVG(boxLocal->topLeft.x));
    text.setAttribute("data-donner-text-box-y",
                      donner::detail::FormatNumberForSVG(boxLocal->topLeft.y));
    text.setAttribute("data-donner-text-box-width",
                      donner::detail::FormatNumberForSVG(boxLocal->size().x));
    text.setAttribute("data-donner-text-box-height",
                      donner::detail::FormatNumberForSVG(boxLocal->size().y));
  }

  previousSelection_ = editor.selectedElements();
  sessionText_ = text;
  sessionEditor_ = &editor;
  createdBySession_ = true;
  documentFromText_ = docFromText;
  boxText_ = boxLocal;
  originText_ = originLocal;
  fontSize_ = kDefaultFontSize;
  content_.clear();
  characterStyles_.clear();
  baseStyle_ = 0;
  activeStyle_ = 0;
  cachedCharWidths_.clear();
  caretIndex_ = 0;
  selectionAnchorIndex_.reset();
  selectingText_ = false;
  state_ = State::Editing;
  pointFrameVisible_ = boxDoc.has_value();
  pointFrameFadeStart_.reset();
  pointFramePointerAnchorDoc_ = boxDoc.has_value() ? std::nullopt : std::make_optional(originDoc);
  resetCaretBlinkPhase();

  editor.applyMutation(EditorCommand::InsertTextCommand(*parent, text, ""));
  editor.setSelection(text);
  editor.flushFrame();
}

void TextTool::loadExistingTextContentAndStyles(const svg::SVGTextElement& text) {
  // Tool-authored soft wraps rejoin without a hard break; foreign tspans without
  // that marker become separate logical lines.
  content_.clear();
  characterStyles_.clear();
  baseStyle_ = StyleFromComputed(text, 0);
  bool sawTspan = false;
  for (std::optional<svg::SVGElement> child = text.firstChild(); child.has_value();
       child = child->nextSibling()) {
    if (child->type() != svg::ElementType::TSpan) {
      continue;
    }
    const bool softWrap = child->getAttribute("data-donner-soft-wrap").has_value();
    const bool sameLine = child->getAttribute("data-donner-same-line").has_value();
    if (sawTspan && !softWrap && !sameLine) {
      content_.push_back(U'\n');
      characterStyles_.push_back(baseStyle_);
    }
    const std::u32string spanContent =
        CodepointsFromUtf8(child->cast<svg::SVGTSpanElement>().textContent());
    content_ += spanContent;
    characterStyles_.insert(characterStyles_.end(), spanContent.size(),
                            StyleFromComputed(*child, baseStyle_));
    sawTspan = true;
  }
  if (!sawTspan) {
    content_ = CodepointsFromUtf8(text.textContent());
    characterStyles_.assign(content_.size(), baseStyle_);
  }
}

void TextTool::loadExistingTextGeometry(const svg::SVGTextElement& text) {
  fontSize_ = ParseNumericAttribute(text, "font-size").value_or(kDefaultFontSize);
  const std::optional<double> xAttr = ParseNumericAttribute(text, "x");
  const std::optional<double> yAttr = ParseNumericAttribute(text, "y");
  originText_ = Vector2d(xAttr.value_or(0.0), yAttr.value_or(0.0));
  if ((!xAttr.has_value() || !yAttr.has_value()) && text.getNumberOfChars() > 0) {
    const Vector2d firstPen = text.getStartPositionOfChar(0).value_or(Vector2d());
    originText_ = Vector2d(xAttr.value_or(firstPen.x), yAttr.value_or(firstPen.y));
  }
  boxText_.reset();
  const std::optional<double> boxWidth = ParseNumericAttribute(text, "data-donner-text-box-width");
  const std::optional<double> boxHeight =
      ParseNumericAttribute(text, "data-donner-text-box-height");
  if (boxWidth.has_value() && boxHeight.has_value()) {
    const Vector2d legacyTopLeft(originText_.x, originText_.y - fontSize_);
    const Vector2d topLeft(
        ParseNumericAttribute(text, "data-donner-text-box-x").value_or(legacyTopLeft.x),
        ParseNumericAttribute(text, "data-donner-text-box-y").value_or(legacyTopLeft.y));
    boxText_ = Box2d(topLeft, topLeft + Vector2d(*boxWidth, *boxHeight));
  }
}

void TextTool::beginEditingSessionForExisting(EditorApp& editor, const svg::SVGTextElement& text,
                                              const Vector2d& documentPoint) {
  beginSessionUndo(editor);
  previousSelection_ = editor.selectedElements();
  sessionText_ = text;
  sessionEditor_ = &editor;
  createdBySession_ = false;
  // One write scope covers child text, attributes, transforms, and character geometry.
  text.withWriteAccess([this, &text, &editor](svg::DocumentWriteAccess&, EntityHandle) {
    documentFromText_ = text.elementFromWorld() * editor.focusedInstanceFromSource();
    loadExistingTextContentAndStyles(text);
    loadExistingTextGeometry(text);
  });

  dragBoxDoc_.reset();
  state_ = State::Editing;
  pointFrameVisible_ = boxText_.has_value() || !createdBySession_;
  pointFrameFadeStart_.reset();
  pointFramePointerAnchorDoc_ =
      boxText_.has_value() ? std::nullopt : std::make_optional(documentPoint);
  cachedCharWidths_ = boxText_.has_value() ? measureCharacterWidths(editor) : std::vector<double>{};
  caretIndex_ = caretIndexAtPoint(documentPoint).value_or(content_.size());
  updateActiveStyleFromCaret();
  selectionAnchorIndex_.reset();
  selectingText_ = false;
  resetCaretBlinkPhase();

  editor.setSelection(text);
  editor.flushFrame();
}

std::optional<svg::DonnerController::TextOccurrenceGeometry> TextTool::textOccurrenceGeometry()
    const {
  if (!sessionText_ || sessionEditor_ == nullptr || !sessionEditor_->focusedUse()) {
    return std::nullopt;
  }
  return svg::DonnerController(sessionEditor_->document().document())
      .textOccurrenceGeometry(sessionEditor_->focusedUse()->cast<svg::SVGGraphicsElement>(),
                              *sessionText_);
}

std::optional<std::size_t> TextTool::caretIndexAtPoint(const Vector2d& documentPoint,
                                                       bool clampToNearestLine) const {
  if (!sessionText_.has_value()) {
    return std::nullopt;
  }

  const Vector2d textPoint = documentFromText_.inverse().transformPosition(documentPoint);
  using CaretCell = OccurrenceCaretCell;
  using CaretLine = OccurrenceCaretLine;
  const auto occurrence = textOccurrenceGeometry();
  const std::vector<CaretLine> caretLines = BuildPreferredCaretLines(occurrence, content_, [this] {
    return sessionText_->withWriteAccess([this](svg::DocumentWriteAccess&, EntityHandle) {
      std::vector<CaretLine> lines;
      const long charCount = sessionText_->getNumberOfChars();
      constexpr double kBaselineYToleranceLocal = 0.25;
      for (long i = 0; i < charCount; ++i) {
        const std::size_t domIndex = static_cast<std::size_t>(i);
        const Vector2d start = sessionText_->getStartPositionOfChar(domIndex).value_or(Vector2d());
        const Vector2d end = sessionText_->getEndPositionOfChar(domIndex).value_or(Vector2d());
        if (lines.empty() ||
            std::abs(start.y - lines.back().baselineY) > kBaselineYToleranceLocal) {
          lines.push_back(CaretLine{.baselineY = start.y,
                                    .minX = std::min(start.x, end.x),
                                    .maxX = std::max(start.x, end.x)});
        }
        CaretLine& line = lines.back();
        line.minX = std::min(line.minX, std::min(start.x, end.x));
        line.maxX = std::max(line.maxX, std::max(start.x, end.x));
        const std::size_t logical = LogicalIndexForDomChar(content_, domIndex);
        line.cells.push_back(CaretCell{.before = logical,
                                       .after = std::min(logical + 1u, content_.size()),
                                       .startX = start.x,
                                       .endX = end.x});
      }
      return lines;
    });
  });
  if (caretLines.empty()) {
    return std::nullopt;
  }

  const TextVerticalMetrics verticalMetrics = ResolveTextVerticalMetrics(*sessionText_, fontSize_);
  const CaretLine* nearestLine = nullptr;
  double nearestLineDistance = 0.0;
  for (const CaretLine& line : caretLines) {
    const double top = line.baselineY - verticalMetrics.ascent;
    const double bottom = line.baselineY + verticalMetrics.descent;
    const bool insideY = textPoint.y >= top && textPoint.y <= bottom;
    const bool insideX = textPoint.x >= line.minX && textPoint.x <= line.maxX;
    if (!clampToNearestLine && (!insideX || !insideY)) {
      continue;
    }
    const double distance =
        textPoint.y < top ? top - textPoint.y : (textPoint.y > bottom ? textPoint.y - bottom : 0.0);
    if (!nearestLine || distance < nearestLineDistance) {
      nearestLine = &line;
      nearestLineDistance = distance;
    }
  }
  if (!nearestLine) {
    return std::nullopt;
  }

  std::size_t nearestCaret = nearestLine->cells.front().before;
  double nearestCaretDistance = std::abs(textPoint.x - nearestLine->cells.front().startX);
  for (const CaretCell& cell : nearestLine->cells) {
    const double beforeDistance = std::abs(textPoint.x - cell.startX);
    if (beforeDistance < nearestCaretDistance) {
      nearestCaret = cell.before;
      nearestCaretDistance = beforeDistance;
    }
    const double afterDistance = std::abs(textPoint.x - cell.endX);
    if (afterDistance < nearestCaretDistance) {
      nearestCaret = cell.after;
      nearestCaretDistance = afterDistance;
    }
  }
  return nearestCaret;
}

std::optional<Box2d> TextTool::sessionFrameLocal() const {
  if (!sessionText_.has_value()) {
    return std::nullopt;
  }
  if (boxText_.has_value()) {
    return boxText_;
  }

  // Point text: use the font em-box rather than glyph ink. Ascender and
  // descender extents then stay stable as the typed characters change.
  const Box2d emBoxLocal =
      sessionText_->withWriteAccess([this](svg::DocumentWriteAccess&, EntityHandle) {
        return sessionText_->objectBoundingBox();
      });
  if (emBoxLocal.isEmpty()) {
    return std::nullopt;
  }
  return emBoxLocal;
}

std::optional<Box2d> TextTool::visibleSessionFrameLocal() const {
  return visibleSessionFrameLocal(textOccurrenceGeometry());
}

std::optional<Box2d> TextTool::visibleSessionFrameLocal(
    const std::optional<svg::DonnerController::TextOccurrenceGeometry>& occurrence) const {
  if (occurrence) {
    if (const auto frame =
            TextOccurrenceFrameLocal(*sessionText_, *occurrence, documentFromText_)) {
      return frame;
    }
  }
  return sessionFrameLocal();
}

std::optional<Box2d> TextTool::interactiveSessionFrameLocal() const {
  if (state_ != State::Editing || !sessionText_.has_value() ||
      (!boxText_.has_value() && !pointFrameVisible_)) {
    return std::nullopt;
  }
  return visibleSessionFrameLocal();
}

SelectionTransformHandleIntent TextTool::frameHandleIntentAtFrame(const Vector2d& documentPoint,
                                                                  double pixelsPerDocUnit,
                                                                  bool includeRotate,
                                                                  const Box2d& frameLocal) const {
  const Vector2d localPoint = documentFromText_.inverse().transformPosition(documentPoint);
  const double docUnitsPerLocalUnit =
      documentFromText_.transformVector(Vector2d(1.0, 0.0)).length();
  const double pixelsPerLocalUnit = pixelsPerDocUnit * docUnitsPerLocalUnit;
  const std::array<Box2d, 1> bounds{frameLocal};
  return HitTestSelectionTransformHandles(std::span<const Box2d>(bounds), localPoint,
                                          pixelsPerLocalUnit, includeRotate);
}

SelectionTransformHandleIntent TextTool::frameHandleIntentAt(const Vector2d& documentPoint,
                                                             double pixelsPerDocUnit,
                                                             bool includeRotate) const {
  const std::optional<Box2d> frameLocal = interactiveSessionFrameLocal();
  if (!frameLocal.has_value()) {
    return {};
  }

  // Hit-test in the text's LOCAL space, where the frame is axis-aligned.
  // On a rotated frame this makes the handle zones (and the rotate ring)
  // track the oriented corners instead of the axis-aligned envelope, and it
  // keeps the returned corner identity in the frame's local space - which is
  // exactly the space the resize gesture operates in.
  return frameHandleIntentAtFrame(documentPoint, pixelsPerDocUnit, includeRotate, *frameLocal);
}

bool TextTool::beginFrameGestureAtPoint(const Vector2d& documentPoint, MouseModifiers modifiers) {
  const std::optional<Box2d> frameLocal = interactiveSessionFrameLocal();
  if (!frameLocal.has_value()) {
    return false;
  }
  const SelectionTransformHandleIntent intent = frameHandleIntentAtFrame(
      documentPoint, modifiers.pixelsPerDocUnit, /*includeRotate=*/!modifiers.shift, *frameLocal);
  if (intent.kind == SelectionTransformHandleKind::None) {
    return false;
  }

  frameStartLocal_ = *frameLocal;
  frameStartDocumentFromText_ = documentFromText_;
  frameCorner_ = intent.corner;
  if (intent.kind == SelectionTransformHandleKind::Resize) {
    frameGesture_ = FrameGesture::Resize;
  } else {
    frameGesture_ = FrameGesture::Rotate;
    // Pivot around the frame's center mapped through the text's transform -
    // for an already-rotated frame this is the oriented quad's center.
    rotateCenterDoc_ =
        documentFromText_.transformPosition((frameLocal->topLeft + frameLocal->bottomRight) * 0.5);
    rotateStartAngleRadians_ = AngleFromCenter(rotateCenterDoc_, documentPoint);
    rotateStartTransform_ = sessionText_->cast<svg::SVGGraphicsElement>().transform();
  }
  return true;
}

void TextTool::updateFrameGesture(EditorApp& editor, const Vector2d& documentPoint) {
  if (frameGesture_ == FrameGesture::None || !sessionText_.has_value()) {
    return;
  }

  if (frameGesture_ == FrameGesture::Rotate) {
    const double angleDelta =
        AngleFromCenter(rotateCenterDoc_, documentPoint) - rotateStartAngleRadians_;
    const Transform2d documentFromStartDocument =
        TransformDocumentAroundPoint(rotateCenterDoc_, Transform2d::Rotate(angleDelta));
    Transform2d textTransform = rotateStartTransform_ * documentFromStartDocument;
    if (editor.focusedUse()) {
      const Transform2d documentFromParent =
          rotateStartTransform_.inverse() * frameStartDocumentFromText_;
      textTransform = rotateStartTransform_ * documentFromParent * documentFromStartDocument *
                      documentFromParent.inverse();
    }
    editor.applyMutation(EditorCommand::SetTransformCommand(*sessionText_, textTransform));
    editor.flushFrame();
    // The element transform changed under the session - refresh the local→
    // document mapping so caret math and subsequent frame hit-tests track
    // the rotated frame.
    documentFromText_ =
        sessionText_->withWriteAccess([this, &editor](svg::DocumentWriteAccess&, EntityHandle) {
          return sessionText_->elementFromWorld() * editor.focusedInstanceFromSource();
        });
    return;
  }

  // Frame resize: recompute a UI-thread preview in text-local space with the
  // opposite corner anchored. Glyphs never scale. DOM attributes and rewrap
  // are deferred to release so pointer moves do no text layout work.
  const Vector2d localPoint =
      frameStartDocumentFromText_.inverse().transformPosition(documentPoint);
  const Vector2d anchor = SelectionTransformCornerPoint(
      frameStartLocal_, OppositeSelectionTransformCorner(frameCorner_));
  const Vector2d startCorner = SelectionTransformCornerPoint(frameStartLocal_, frameCorner_);

  // Clamp the moving corner to its side of the anchor so the frame never
  // inverts or collapses.
  constexpr double kMinFrameExtent = 1.0;
  const double signX = startCorner.x >= anchor.x ? 1.0 : -1.0;
  const double signY = startCorner.y >= anchor.y ? 1.0 : -1.0;
  const double extentX = std::max(kMinFrameExtent, (localPoint.x - anchor.x) * signX);
  const double extentY = std::max(kMinFrameExtent, (localPoint.y - anchor.y) * signY);
  const Vector2d movingCorner = anchor + Vector2d(extentX * signX, extentY * signY);
  const Box2d newFrame(
      Vector2d(std::min(anchor.x, movingCorner.x), std::min(anchor.y, movingCorner.y)),
      Vector2d(std::max(anchor.x, movingCorner.x), std::max(anchor.y, movingCorner.y)));

  boxText_ = newFrame;
}

void TextTool::commitFrameResize(EditorApp& editor) {
  if (!sessionText_.has_value() || !boxText_.has_value()) {
    return;
  }

  const Box2d newFrame = *boxText_;
  editor.applyMutation(EditorCommand::SetAttributeCommand(
      *sessionText_, "x", donner::detail::FormatNumberForSVG(originText_.x)));
  editor.applyMutation(EditorCommand::SetAttributeCommand(
      *sessionText_, "y", donner::detail::FormatNumberForSVG(originText_.y)));
  editor.applyMutation(
      EditorCommand::SetAttributeCommand(*sessionText_, "data-donner-text-box-x",
                                         donner::detail::FormatNumberForSVG(newFrame.topLeft.x)));
  editor.applyMutation(
      EditorCommand::SetAttributeCommand(*sessionText_, "data-donner-text-box-y",
                                         donner::detail::FormatNumberForSVG(newFrame.topLeft.y)));
  editor.applyMutation(
      EditorCommand::SetAttributeCommand(*sessionText_, "data-donner-text-box-width",
                                         donner::detail::FormatNumberForSVG(newFrame.size().x)));
  editor.applyMutation(
      EditorCommand::SetAttributeCommand(*sessionText_, "data-donner-text-box-height",
                                         donner::detail::FormatNumberForSVG(newFrame.size().y)));
  syncContentToDom(editor);
}

void TextTool::insertCodepoint(EditorApp& editor, char32_t codepoint) {
  const std::array<char32_t, 1> codepoints{codepoint};
  insertCodepoints(editor, codepoints);
}

void TextTool::insertCodepoints(EditorApp& editor, std::span<const char32_t> codepoints) {
  if (state_ != State::Editing || codepoints.empty()) {
    return;
  }

  std::u32string inserted;
  inserted.reserve(codepoints.size());
  for (const char32_t codepoint : codepoints) {
    if (IsInsertableCodepoint(codepoint)) {
      inserted.push_back(codepoint);
    }
  }
  if (inserted.empty()) {
    return;
  }

  deleteSelection();
  content_.insert(content_.begin() + static_cast<std::ptrdiff_t>(caretIndex_), inserted.begin(),
                  inserted.end());
  characterStyles_.insert(characterStyles_.begin() + static_cast<std::ptrdiff_t>(caretIndex_),
                          inserted.size(), activeStyle_);
  caretIndex_ += inserted.size();
  resetCaretBlinkPhase();
  hidePointFrameAfterTyping();
  syncContentToDom(editor);
}

void TextTool::insertNewline(EditorApp& editor) {
  if (state_ != State::Editing) {
    return;
  }
  deleteSelection();
  content_.insert(content_.begin() + static_cast<std::ptrdiff_t>(caretIndex_), U'\n');
  characterStyles_.insert(characterStyles_.begin() + static_cast<std::ptrdiff_t>(caretIndex_),
                          activeStyle_);
  ++caretIndex_;
  resetCaretBlinkPhase();
  hidePointFrameAfterTyping();
  syncContentToDom(editor);
}

void TextTool::backspace(EditorApp& editor) {
  if (state_ != State::Editing) {
    return;
  }
  if (deleteSelection()) {
    resetCaretBlinkPhase();
    hidePointFrameAfterTyping();
    syncContentToDom(editor);
    return;
  }
  if (caretIndex_ == 0) {
    return;
  }
  content_.erase(content_.begin() + static_cast<std::ptrdiff_t>(caretIndex_) - 1);
  characterStyles_.erase(characterStyles_.begin() + static_cast<std::ptrdiff_t>(caretIndex_) - 1);
  --caretIndex_;
  updateActiveStyleFromCaret();
  resetCaretBlinkPhase();
  hidePointFrameAfterTyping();
  syncContentToDom(editor);
}

void TextTool::deleteForward(EditorApp& editor) {
  if (state_ != State::Editing) {
    return;
  }
  if (deleteSelection()) {
    resetCaretBlinkPhase();
    hidePointFrameAfterTyping();
    syncContentToDom(editor);
    return;
  }
  if (caretIndex_ >= content_.size()) {
    return;
  }
  content_.erase(content_.begin() + static_cast<std::ptrdiff_t>(caretIndex_));
  characterStyles_.erase(characterStyles_.begin() + static_cast<std::ptrdiff_t>(caretIndex_));
  resetCaretBlinkPhase();
  hidePointFrameAfterTyping();
  syncContentToDom(editor);
}

void TextTool::moveCaret(EditorApp& editor, CaretMove move, bool extendSelection) {
  if (state_ != State::Editing) {
    return;
  }

  if (extendSelection) {
    if (!selectionAnchorIndex_.has_value()) {
      selectionAnchorIndex_ = caretIndex_;
    }
  } else if (const std::optional<SelectionRange> selection = selectionRange();
             selection.has_value() && (move == CaretMove::Left || move == CaretMove::Right ||
                                       move == CaretMove::Up || move == CaretMove::Down)) {
    caretIndex_ =
        (move == CaretMove::Left || move == CaretMove::Up) ? selection->start : selection->end;
    selectionAnchorIndex_.reset();
    updateActiveStyleFromCaret();
    resetCaretBlinkPhase();
    return;
  } else {
    selectionAnchorIndex_.reset();
  }

  const std::vector<std::u32string> lines = displayLines(editor);
  const auto [line, column] = caretLineColumn(lines);

  switch (move) {
    case CaretMove::Left:
      if (caretIndex_ > 0) {
        --caretIndex_;
      }
      break;
    case CaretMove::Right:
      if (caretIndex_ < content_.size()) {
        ++caretIndex_;
      }
      break;
    case CaretMove::LineStart: caretIndex_ -= column; break;
    case CaretMove::LineEnd: {
      const std::u32string& current = lines[line];
      const std::size_t visibleLength =
          !current.empty() && current.back() == U'\n' ? current.size() - 1u : current.size();
      caretIndex_ += visibleLength - column;
      break;
    }
    case CaretMove::Up:
    case CaretMove::Down: {
      const std::size_t targetLine = move == CaretMove::Up ? (line > 0 ? line - 1u : 0u)
                                                           : std::min(line + 1u, lines.size() - 1u);
      if (targetLine == line) {
        break;
      }
      std::size_t index = 0;
      for (std::size_t i = 0; i < targetLine; ++i) {
        index += lines[i].size();
      }
      const std::u32string& target = lines[targetLine];
      const std::size_t targetVisible =
          !target.empty() && target.back() == U'\n' ? target.size() - 1u : target.size();
      caretIndex_ = index + std::min(column, targetVisible);
      break;
    }
  }
  if (selectionAnchorIndex_ == caretIndex_) {
    selectionAnchorIndex_.reset();
  }
  updateActiveStyleFromCaret();
  resetCaretBlinkPhase();
}

void TextTool::selectAll() {
  if (state_ != State::Editing) {
    return;
  }
  selectionAnchorIndex_ = 0u;
  caretIndex_ = content_.size();
  selectingText_ = false;
  if (content_.empty()) {
    selectionAnchorIndex_.reset();
  }
  resetCaretBlinkPhase();
}

std::optional<TextTool::SelectionRange> TextTool::selectionRange() const {
  if (!selectionAnchorIndex_.has_value() || *selectionAnchorIndex_ == caretIndex_) {
    return std::nullopt;
  }
  return SelectionRange{
      .start = std::min(*selectionAnchorIndex_, caretIndex_),
      .end = std::max(*selectionAnchorIndex_, caretIndex_),
  };
}

bool TextTool::deleteSelection() {
  const std::optional<SelectionRange> selection = selectionRange();
  if (!selection.has_value()) {
    return false;
  }
  content_.erase(content_.begin() + static_cast<std::ptrdiff_t>(selection->start),
                 content_.begin() + static_cast<std::ptrdiff_t>(selection->end));
  characterStyles_.erase(characterStyles_.begin() + static_cast<std::ptrdiff_t>(selection->start),
                         characterStyles_.begin() + static_cast<std::ptrdiff_t>(selection->end));
  caretIndex_ = selection->start;
  selectionAnchorIndex_.reset();
  selectingText_ = false;
  return true;
}

void TextTool::toggleBold(EditorApp& editor) {
  toggleStyle(editor, kBold);
}

void TextTool::toggleItalic(EditorApp& editor) {
  toggleStyle(editor, kItalic);
}

void TextTool::toggleUnderline(EditorApp& editor) {
  toggleStyle(editor, kUnderline);
}

TextTool::ActiveStyle TextTool::activeStyle() const {
  return {.bold = (activeStyle_ & kBold) != 0,
          .italic = (activeStyle_ & kItalic) != 0,
          .underline = (activeStyle_ & kUnderline) != 0};
}

void TextTool::updateActiveStyleFromCaret() {
  if (caretIndex_ > 0 && caretIndex_ - 1u < characterStyles_.size()) {
    activeStyle_ = characterStyles_[caretIndex_ - 1u];
  } else if (!characterStyles_.empty()) {
    activeStyle_ = characterStyles_.front();
  } else {
    activeStyle_ = baseStyle_;
  }
}

void TextTool::clearInheritedUnderline(EditorApp& editor) {
  const svg::TextDecoration decoration =
      sessionText_->getComputedStyle().textDecoration.get().value();
  std::string remaining;
  if (svg::hasFlag(decoration, svg::TextDecoration::Overline)) {
    remaining = "overline";
  }
  if (svg::hasFlag(decoration, svg::TextDecoration::LineThrough)) {
    if (!remaining.empty()) {
      remaining += ' ';
    }
    remaining += "line-through";
  }
  if (remaining.empty()) {
    remaining = "none";
  }
  const auto existingStyle = sessionText_->getAttribute("style");
  std::string inlineStyle =
      existingStyle.has_value() ? std::string(std::string_view(*existingStyle)) : std::string();
  if (!inlineStyle.empty() && inlineStyle.back() != ';') {
    inlineStyle += ';';
  }
  inlineStyle += "text-decoration: " + remaining + " !important";
  editor.applyMutation(EditorCommand::SetAttributeCommand(*sessionText_, "style", inlineStyle));
  editor.flushFrame();
  baseStyle_ &= ~kUnderline;
}

void TextTool::toggleStyle(EditorApp& editor, unsigned char bit) {
  if (state_ != State::Editing || !sessionText_.has_value()) {
    return;
  }
  if (const std::optional<SelectionRange> range = selectionRange()) {
    const bool allEnabled =
        std::all_of(characterStyles_.begin() + range->start, characterStyles_.begin() + range->end,
                    [bit](unsigned char style) { return (style & bit) != 0; });
    if (bit == kUnderline && allEnabled && (baseStyle_ & kUnderline) != 0) {
      clearInheritedUnderline(editor);
    }
    for (std::size_t i = range->start; i < range->end; ++i) {
      characterStyles_[i] = allEnabled ? characterStyles_[i] & ~bit : characterStyles_[i] | bit;
    }
    activeStyle_ = characterStyles_[range->start];
    syncContentToDom(editor);
  } else {
    activeStyle_ ^= bit;
  }
}

bool TextTool::commit(EditorApp& editor) {
  if (state_ != State::Editing) {
    if (state_ == State::DraggingBox) {
      state_ = State::Idle;
      dragBoxDoc_.reset();
    }
    return false;
  }

  const bool empty = content_.empty();
  if (empty && sessionText_.has_value() && createdBySession_) {
    // An empty session leaves the document unchanged: delete the created
    // element (soft delete, no undo entry) and restore the prior selection.
    editor.applyMutation(EditorCommand::DeleteElementCommand(*sessionText_));
    if (previousSelection_.empty()) {
      editor.clearSelection();
    } else {
      editor.setSelection(previousSelection_);
    }
    editor.flushFrame();
  } else if (empty && sessionText_.has_value()) {
    // Emptying an existing element deletes it - as a real undoable edit,
    // since the pre-session document had content here.
    editor.applyMutation(EditorCommand::DeleteElementCommand(*sessionText_));
    editor.clearSelection();
    if (sessionBeforeSource_.has_value()) {
      editor.recordDocumentSourceUndoOnNextFlush(
          "Delete text", editor.document().document().svgElement(), *sessionBeforeSource_);
    }
    editor.flushFrame();
  } else if (sessionText_.has_value() && sessionBeforeSource_.has_value() &&
             editor.document().document().source() != *sessionBeforeSource_) {
    // Skip the undo entry when the session changed nothing (e.g. the user
    // clicked into existing text and clicked away without typing).
    editor.recordDocumentSourceUndoOnNextFlush(createdBySession_ ? "Insert text" : "Edit text",
                                               *sessionText_, *sessionBeforeSource_);
    editor.flushFrame();
  }

  cancel();
  return true;
}

void TextTool::cancel() {
  state_ = State::Idle;
  frameGesture_ = FrameGesture::None;
  sessionText_.reset();
  sessionEditor_ = nullptr;
  createdBySession_ = true;
  documentFromText_ = Transform2d();
  boxText_.reset();
  dragBoxDoc_.reset();
  pendingDoubleClick_ = false;
  content_.clear();
  characterStyles_.clear();
  baseStyle_ = 0;
  activeStyle_ = 0;
  cachedCharWidths_.clear();
  caretIndex_ = 0;
  selectionAnchorIndex_.reset();
  selectingText_ = false;
  sessionBeforeSource_.reset();
  previousSelection_.clear();
  pointFrameVisible_ = false;
  pointFrameFadeStart_.reset();
  pointFramePointerAnchorDoc_.reset();
}

void TextTool::applyStyleRunAttributes(svg::SVGTSpanElement& tspan, unsigned char style) const {
  std::string inlineStyle;
  if ((style & kBold) != (baseStyle_ & kBold)) {
    const std::string_view value = style & kBold ? "bold" : "normal";
    tspan.setAttribute("font-weight", value);
    inlineStyle += "font-weight: " + std::string(value) + ";";
  }
  if ((style & kItalic) != (baseStyle_ & kItalic)) {
    const std::string_view value = style & kItalic ? "italic" : "normal";
    tspan.setAttribute("font-style", value);
    inlineStyle += "font-style: " + std::string(value) + ";";
  }
  if ((style & kUnderline) != (baseStyle_ & kUnderline)) {
    const std::string_view value = style & kUnderline ? "underline" : "none";
    tspan.setAttribute("text-decoration", value);
    inlineStyle += "text-decoration: " + std::string(value) + ";";
  }
  if (!inlineStyle.empty()) {
    tspan.setAttribute("style", inlineStyle);
  }
}

void TextTool::appendStyleRun(EditorApp& editor, svg::SVGDocument& document,
                              const std::vector<std::u32string>& lines, std::size_t lineIndex,
                              const std::u32string& visible, std::size_t runStart,
                              std::size_t runEnd, unsigned char style, double lineHeight) {
  svg::SVGTSpanElement tspan = svg::SVGTSpanElement::Create(document);
  if (runStart == 0u) {
    if (lines.size() > 1u) {
      tspan.setAttribute("x", donner::detail::FormatNumberForSVG(originText_.x));
    }
    if (lineIndex > 0u) {
      tspan.setAttribute("dy", donner::detail::FormatNumberForSVG(lineHeight));
      const std::u32string& previous = lines[lineIndex - 1u];
      if (previous.empty() || previous.back() != U'\n') {
        tspan.setAttribute("data-donner-soft-wrap", "true");
      }
    }
  } else {
    tspan.setAttribute("data-donner-same-line", "true");
  }
  applyStyleRunAttributes(tspan, style);
  editor.applyMutation(EditorCommand::InsertTextCommand(
      *sessionText_, tspan, Utf8FromCodepoints(visible.substr(runStart, runEnd - runStart))));
}

void TextTool::appendStyledLine(EditorApp& editor, svg::SVGDocument& document,
                                const std::vector<std::u32string>& lines, std::size_t lineIndex,
                                std::size_t logicalOffset, double lineHeight) {
  const std::u32string& line = lines[lineIndex];
  const std::u32string visible = StripHardBreak(line);
  std::size_t runStart = 0;
  do {
    const unsigned char style = logicalOffset + runStart < characterStyles_.size()
                                    ? characterStyles_[logicalOffset + runStart]
                                    : baseStyle_;
    std::size_t runEnd = runStart + 1u;
    while (runEnd < visible.size() && characterStyles_[logicalOffset + runEnd] == style) {
      ++runEnd;
    }
    appendStyleRun(editor, document, lines, lineIndex, visible, runStart, runEnd, style,
                   lineHeight);
    runStart = runEnd;
  } while (runStart < visible.size());
}

void TextTool::rebuildDomFromLines(EditorApp& editor, const std::vector<std::u32string>& lines) {
  // Remove existing children; SetTextContent handles bare text.
  std::vector<svg::SVGElement> children;
  sessionText_->withReadAccess([this, &children](svg::DocumentReadAccess&, EntityHandle) {
    for (std::optional<svg::SVGElement> child = sessionText_->firstChild(); child.has_value();
         child = child->nextSibling()) {
      children.push_back(*child);
    }
  });
  for (const svg::SVGElement& child : children) {
    editor.applyMutation(EditorCommand::DeleteElementCommand(child));
  }

  const bool hasStyleRuns =
      std::any_of(characterStyles_.begin(), characterStyles_.end(),
                  [this](unsigned char style) { return style != baseStyle_; });
  if (lines.size() <= 1u && !hasStyleRuns) {
    const std::u32string visible = lines.empty() ? std::u32string() : StripHardBreak(lines[0]);
    editor.applyMutation(
        EditorCommand::SetTextContentCommand(*sessionText_, Utf8FromCodepoints(visible)));
  } else {
    editor.applyMutation(EditorCommand::SetTextContentCommand(*sessionText_, ""));
    svg::SVGDocument& document = editor.document().document();
    const double lineHeight = fontSize_ * kLineHeightFactor;
    std::size_t logicalOffset = 0;
    for (std::size_t index = 0; index < lines.size(); ++index) {
      appendStyledLine(editor, document, lines, index, logicalOffset, lineHeight);
      logicalOffset += lines[index].size();
    }
  }
  editor.flushFrame();
}

void TextTool::syncContentToDom(EditorApp& editor) {
  if (!sessionText_.has_value()) {
    return;
  }
  // Point text can query the adjacent glyph without an O(n) full-run scan.
  const std::vector<std::u32string> lines = displayLines(editor);
  rebuildDomFromLines(editor, lines);
  if (!boxText_.has_value()) {
    cachedCharWidths_.clear();
    return;
  }
  cachedCharWidths_ = measureCharacterWidths(editor);
  const std::vector<std::u32string> rewrapped = displayLines(editor);
  if (rewrapped != lines) {
    rebuildDomFromLines(editor, rewrapped);
    cachedCharWidths_ = measureCharacterWidths(editor);
  }
}

std::vector<std::u32string> TextTool::displayLines(EditorApp& editor) const {
  (void)editor;
  // Split on hard breaks; each stored line KEEPS its trailing '\n' so caret
  // index math can sum line sizes directly.
  std::vector<std::u32string> hardLines;
  std::u32string current;
  for (const char32_t cp : content_) {
    current.push_back(cp);
    if (cp == U'\n') {
      hardLines.push_back(std::move(current));
      current.clear();
    }
  }
  hardLines.push_back(std::move(current));

  if (!boxText_.has_value() || cachedCharWidths_.empty()) {
    return hardLines;
  }

  // Greedy word wrap against the box width, using the measured width of each
  // non-newline code point. `widthIndex` walks cachedCharWidths_ in lockstep
  // with the non-newline code points of content_.
  const double boxWidth = boxText_->size().x;
  std::vector<std::u32string> wrapped;
  std::size_t widthIndex = 0;
  for (const std::u32string& hardLine : hardLines) {
    std::u32string line;
    double lineWidth = 0.0;
    std::size_t lastSpaceInLine = std::u32string::npos;
    for (const char32_t cp : hardLine) {
      if (cp == U'\n') {
        line.push_back(cp);
        break;
      }
      const double width =
          widthIndex < cachedCharWidths_.size() ? cachedCharWidths_[widthIndex] : 0.0;
      ++widthIndex;
      line.push_back(cp);
      lineWidth += width;
      if (cp == U' ') {
        lastSpaceInLine = line.size() - 1u;
      }
      if (lineWidth > boxWidth && line.size() > 1u) {
        // Break after the last space when there is one; otherwise break
        // before this code point.
        std::u32string remainder;
        if (lastSpaceInLine != std::u32string::npos && lastSpaceInLine + 1u < line.size()) {
          remainder = line.substr(lastSpaceInLine + 1u);
          line.erase(lastSpaceInLine + 1u);
        } else {
          remainder.push_back(line.back());
          line.pop_back();
        }
        wrapped.push_back(std::move(line));
        line = std::move(remainder);
        lineWidth = 0.0;
        lastSpaceInLine = std::u32string::npos;
        for (std::size_t i = 0; i < line.size(); ++i) {
          const std::size_t remainderWidthIndex = widthIndex - line.size() + i;
          lineWidth += remainderWidthIndex < cachedCharWidths_.size()
                           ? cachedCharWidths_[remainderWidthIndex]
                           : 0.0;
          if (line[i] == U' ') {
            lastSpaceInLine = i;
          }
        }
      }
    }
    wrapped.push_back(std::move(line));
  }
  return wrapped;
}

std::vector<double> TextTool::measureCharacterWidths(EditorApp& editor) const {
  (void)editor;
  if (!sessionText_.has_value()) {
    return {};
  }

  return sessionText_->withWriteAccess([this](svg::DocumentWriteAccess&,
                                              EntityHandle) -> std::vector<double> {
    std::vector<double> widths;
    const long count = sessionText_->getNumberOfChars();
    widths.reserve(static_cast<std::size_t>(std::max(0L, count)));
    for (long i = 0; i < count; ++i) {
      const Vector2d start =
          sessionText_->getStartPositionOfChar(static_cast<std::size_t>(i)).value_or(Vector2d());
      const Vector2d end =
          sessionText_->getEndPositionOfChar(static_cast<std::size_t>(i)).value_or(Vector2d());
      widths.push_back(std::abs(end.x - start.x));
    }
    return widths;
  });
}

std::pair<std::size_t, std::size_t> TextTool::caretLineColumn(
    const std::vector<std::u32string>& lines) const {
  std::size_t remaining = caretIndex_;
  for (std::size_t line = 0; line < lines.size(); ++line) {
    const std::u32string& stored = lines[line];
    const bool hardBreak = !stored.empty() && stored.back() == U'\n';
    const std::size_t visible = hardBreak ? stored.size() - 1u : stored.size();
    // A caret exactly at a hard break belongs to the END of this line; a
    // caret at a soft (wrap) boundary belongs to the START of the next line,
    // where the next typed character will land.
    if (remaining < visible || (hardBreak && remaining == visible) || line + 1u == lines.size()) {
      return {line, std::min(remaining, visible)};
    }
    remaining -= stored.size();
    if (!hardBreak && remaining == 0 && line + 1u < lines.size()) {
      return {line + 1u, 0u};
    }
  }
  return {lines.empty() ? 0u : lines.size() - 1u, 0u};
}

void TextTool::beginSessionUndo(EditorApp& editor) {
  if (sessionBeforeSource_.has_value()) {
    return;
  }
  if (editor.document().hasDocument() && editor.document().document().hasSourceStore()) {
    sessionBeforeSource_ = std::string(editor.document().document().source());
  }
}

std::optional<TextTool::DragPreviewChrome> TextTool::dragPreviewChrome() const {
  if (state_ != State::DraggingBox || !dragBoxDoc_.has_value()) {
    return std::nullopt;
  }

  const Box2d& box = *dragBoxDoc_;
  // Mirror the creation rule from onMouseUp: the first baseline sits one
  // default font size below the box top. While the drag is still shallower
  // than that, clamp the baseline (and the I-beam that hangs off it) into
  // the box so the preview never pokes outside the frame.
  const double baselineY = std::min(box.topLeft.y + kDefaultFontSize, box.bottomRight.y);
  // Inset the baseline and I-beam slightly so they read as content guides,
  // not part of the frame.
  const double inset = std::min(kDefaultFontSize * 0.15, box.size().x * 0.25);

  DragPreviewChrome preview;
  preview.boxDoc = box;
  preview.baselineStartDoc = Vector2d(box.topLeft.x + inset, baselineY);
  preview.baselineEndDoc = Vector2d(box.bottomRight.x - inset, baselineY);

  const double ibeamX = box.topLeft.x + inset;
  const double ibeamTop = std::max(baselineY - kDefaultFontSize * 0.9, box.topLeft.y);
  const double ibeamBottom = std::min(baselineY + kDefaultFontSize * 0.25, box.bottomRight.y);
  preview.ibeamTopDoc = Vector2d(ibeamX, ibeamTop);
  preview.ibeamBottomDoc = Vector2d(ibeamX, ibeamBottom);
  return preview;
}

bool TextTool::CaretBlinkVisibleAtPhase(double secondsSincePhaseReset) {
  if (secondsSincePhaseReset <= 0.0) {
    return true;
  }
  const double phase = std::fmod(secondsSincePhaseReset, 2.0 * kCaretBlinkHalfPeriodSeconds);
  return phase < kCaretBlinkHalfPeriodSeconds;
}

double TextTool::SecondsUntilCaretBlinkFlip(double secondsSincePhaseReset) {
  if (secondsSincePhaseReset <= 0.0) {
    return kCaretBlinkHalfPeriodSeconds;
  }
  const double phase = std::fmod(secondsSincePhaseReset, kCaretBlinkHalfPeriodSeconds);
  const double untilFlip = kCaretBlinkHalfPeriodSeconds - phase;
  return untilFlip > 0.0 ? untilFlip : kCaretBlinkHalfPeriodSeconds;
}

bool TextTool::caretBlinkVisible() const {
  if (state_ != State::Editing) {
    return true;
  }
  const double elapsed =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - caretBlinkPhaseStart_)
          .count();
  return CaretBlinkVisibleAtPhase(elapsed);
}

std::optional<float> TextTool::nextCaretBlinkWakeSeconds() const {
  if (state_ != State::Editing) {
    return std::nullopt;
  }
  const double elapsed =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - caretBlinkPhaseStart_)
          .count();
  return static_cast<float>(SecondsUntilCaretBlinkFlip(elapsed));
}

void TextTool::notifyPointerMoved(const Vector2d& documentPoint) {
  if (state_ != State::Editing || boxText_.has_value()) {
    return;
  }
  if (pointFramePointerAnchorDoc_.has_value() &&
      (documentPoint - *pointFramePointerAnchorDoc_).lengthSquared() <= 1e-12) {
    return;
  }
  pointFramePointerAnchorDoc_ = documentPoint;
  pointFrameVisible_ = true;
  pointFrameFadeStart_.reset();
}

void TextTool::hidePointFrameAfterTyping() {
  if (boxText_.has_value() || !pointFrameVisible_) {
    return;
  }
  pointFrameVisible_ = false;
  pointFrameFadeStart_ = std::chrono::steady_clock::now();
}

float TextTool::pointFrameOpacity() const {
  if (boxText_.has_value() || pointFrameVisible_) {
    return 1.0f;
  }
  if (!pointFrameFadeStart_.has_value()) {
    return 0.0f;
  }
  const double elapsed =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - *pointFrameFadeStart_)
          .count();
  return static_cast<float>(std::clamp(1.0 - elapsed / kPointFrameFadeSeconds, 0.0, 1.0));
}

std::optional<float> TextTool::nextPointFrameFadeWakeSeconds() const {
  if (state_ != State::Editing || !pointFrameFadeStart_.has_value()) {
    return std::nullopt;
  }
  const double elapsed =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - *pointFrameFadeStart_)
          .count();
  const double remaining = kPointFrameFadeSeconds - elapsed;
  if (remaining <= 0.0) {
    return std::nullopt;
  }
  constexpr float kAnimationFrameSeconds = 1.0f / 60.0f;
  return std::min(kAnimationFrameSeconds, static_cast<float>(remaining));
}

std::optional<svg::DocumentWriteAccess> TextTool::tryEditingAccess(EditorApp& editor) const {
  if (state_ != State::Editing || !sessionText_.has_value()) {
    return std::nullopt;
  }
  return editor.document().document().tryWriteAccess();
}

std::optional<TextTool::EditingChrome> TextTool::editingChrome(EditorApp& editor) const {
  const auto access = tryEditingAccess(editor);
  if (!access.has_value()) {
    return std::nullopt;
  }
  const std::vector<std::u32string> lines = displayLines(const_cast<EditorApp&>(editor));
  const auto [line, column] = caretLineColumn(lines);
  const auto occurrence = textOccurrenceGeometry();

  // Caret X: origin plus the measured widths of the code points before the
  // caret on its display line. Caret Y: the line's baseline. Both computed
  // in the text's local space, then mapped to document space.
  double caretX = originText_.x;
  std::size_t widthIndex = 0;
  for (std::size_t i = 0; i < line; ++i) {
    for (const char32_t cp : lines[i]) {
      if (cp != U'\n') {
        ++widthIndex;
      }
    }
  }
  if (!boxText_.has_value() && column > 0u) {
    // Point text has no wrapping dependency on cached widths. Read just the
    // glyph adjacent to the caret instead of scanning every glyph after each
    // edit. DOM character indices exclude the logical hard-break markers.
    const std::size_t domCharsBeforeCaret = DomCharsBeforeLogicalIndex(content_, caretIndex_);
    if (domCharsBeforeCaret > 0u) {
      caretX = sessionText_->withWriteAccess(
          [this, domChar = domCharsBeforeCaret - 1u](svg::DocumentWriteAccess&, EntityHandle) {
            return sessionText_->getEndPositionOfChar(domChar).value_or(Vector2d()).x;
          });
    }
  } else {
    for (std::size_t i = 0; i < column; ++i) {
      caretX += widthIndex < cachedCharWidths_.size() ? cachedCharWidths_[widthIndex] : 0.0;
      ++widthIndex;
    }
  }

  const double lineHeight = VisibleLineHeight(occurrence, fontSize_ * kLineHeightFactor);
  const double baselineY = originText_.y + static_cast<double>(line) * lineHeight;
  const TextVerticalMetrics verticalMetrics =
      VisibleVerticalMetrics(occurrence, ResolveTextVerticalMetrics(*sessionText_, fontSize_));
  double caretTop = baselineY - verticalMetrics.ascent;
  double caretBottom = baselineY + verticalMetrics.descent;
  const std::optional<OccurrenceCaretChrome> occurrenceChrome = BuildOptionalOccurrenceCaretChrome(
      occurrence, content_, caretIndex_, line > 0u && column == 0u, caretX, caretTop, caretBottom);
  ApplyOccurrenceCaretChrome(occurrenceChrome, caretX, caretTop, caretBottom);

  EditingChrome chrome;
  chrome.caretTopDoc = documentFromText_.transformPosition(Vector2d(caretX, caretTop));
  chrome.caretBottomDoc = documentFromText_.transformPosition(Vector2d(caretX, caretBottom));
  const float frameOpacity = pointFrameOpacity();
  const std::optional<Box2d> frameLocal = visibleSessionFrameLocal(occurrence);
  if (frameLocal.has_value()) {
    chrome.frameCornersDoc = FrameCornersDoc(documentFromText_, *frameLocal);
    chrome.frameOpacity = frameOpacity;
  }
  if (const std::optional<SelectionRange> selection = selectionRange(); selection.has_value()) {
    std::vector<std::size_t> displayLineByLogicalIndex;
    displayLineByLogicalIndex.reserve(content_.size());
    for (std::size_t displayLine = 0u; displayLine < lines.size(); ++displayLine) {
      for (std::size_t column = 0u; column < lines[displayLine].size(); ++column) {
        displayLineByLogicalIndex.push_back(displayLine);
      }
    }
    const std::vector<Box2d> selectedLineExtents =
        occurrence
            ? BuildSelectedLineExtents(content_, *selection, displayLineByLogicalIndex,
                                       lines.size(), verticalMetrics, occurrence->characters.size(),
                                       [&](std::size_t domIndex) {
                                         const auto& character = occurrence->characters[domIndex];
                                         return std::pair(character.startPosition,
                                                          character.endPosition);
                                       })
            : sessionText_->withWriteAccess([&](svg::DocumentWriteAccess&, EntityHandle) {
                const std::size_t domCharCount =
                    static_cast<std::size_t>(std::max(0L, sessionText_->getNumberOfChars()));
                return BuildSelectedLineExtents(
                    content_, *selection, displayLineByLogicalIndex, lines.size(), verticalMetrics,
                    domCharCount, [&](std::size_t domIndex) {
                      return std::pair(
                          sessionText_->getStartPositionOfChar(domIndex).value_or(Vector2d()),
                          sessionText_->getEndPositionOfChar(domIndex).value_or(Vector2d()));
                    });
              });
    chrome.selectionQuadsDoc.reserve(selectedLineExtents.size());
    for (const Box2d& extent : selectedLineExtents) {
      chrome.selectionQuadsDoc.push_back(FrameCornersDoc(documentFromText_, extent));
    }
  }
  chrome.sourceIdentity =
      PresentationIdentity{.documentGeneration = editor.document().documentGeneration(),
                           .documentRevision = editor.document().document().handle()->revision(),
                           .version = editor.document().currentFrameVersion(),
                           .geometryRevision = editor.document().nonTransformRevision(),
                           .fontResourceRevision = editor.document().fontResourceRevision()};
  chrome.canvasSize = editor.document().document().canvasSize();
  chrome.subject = sessionText_->entity();
  return chrome;
}

}  // namespace donner::editor
