// @file
#include "donner/svg/components/text/TextSystem.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <optional>
#include <utility>
#include <vector>

#include "donner/base/Utf8.h"
#include "donner/base/xml/components/AttributesComponent.h"
#include "donner/base/xml/components/TreeComponent.h"
#include "donner/svg/components/ConditionalProcessingComponent.h"
#include "donner/svg/components/ElementTypeComponent.h"
#include "donner/svg/components/PathLengthComponent.h"
#include "donner/svg/components/SVGDocumentContext.h"
#include "donner/svg/components/animation/AnimationBaseValue.h"
#include "donner/svg/components/animation/AnimationValueSampler.h"
#include "donner/svg/components/layout/LayoutSystem.h"
#include "donner/svg/components/shape/ComputedPathComponent.h"
#include "donner/svg/components/shape/PathComponent.h"
#include "donner/svg/components/shape/StrokeGeometry.h"
#include "donner/svg/components/style/ComputedStyleComponent.h"
#include "donner/svg/components/text/TextComponent.h"
#include "donner/svg/components/text/TextContentProjection.h"
#include "donner/svg/components/text/TextPositioningComponent.h"
#include "donner/svg/components/text/TextRootComponent.h"
#include "donner/svg/core/Display.h"
#include "donner/svg/graph/Reference.h"
#include "donner/svg/parser/PathParser.h"
#include "donner/svg/text/BidiControl.h"

namespace donner::svg::components {

namespace {

using LanguageTags = std::array<uint32_t, 3>;

constexpr bool IsAsciiLetter(char ch) {
  return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z');
}

constexpr bool IsAsciiAlnum(char ch) {
  return IsAsciiLetter(ch) || (ch >= '0' && ch <= '9');
}

constexpr uint32_t PackTag(std::string_view text) {
  uint32_t tag = 0;
  for (size_t i = 0; i < 4; ++i) {
    tag = (tag << 8) | static_cast<uint8_t>(i < text.size() ? text[i] : ' ');
  }
  return tag;
}

bool SubtagMatches(const char* start, const char* limit, const char* tag, size_t size) {
  if (start > limit) {
    return false;
  }
  std::string_view text(start, limit - start);
  for (size_t i = text.find(std::string_view(tag, size)); i != std::string_view::npos;
       i = text.find(std::string_view(tag, size), i + size)) {
    if (i + size == text.size() || text[i + size] == '-') {
      return true;
    }
  }
  return false;
}

bool LanguageMatches(const char* start, const char* limit, const char* tag, size_t size) {
  if (start > limit) {
    return false;
  }
  const std::string_view text(start, limit - start);
  return text.starts_with(std::string_view(tag, size)) &&
         (text.size() == size || text[size] == '-');
}

struct LangTag {
  uint32_t language;
  uint32_t tag;
};
struct LangTagRange {
  uint32_t language;
  uint16_t offset;
  uint8_t count;
};

#include "third_party/harfbuzz-language-data/OpenTypeLanguageData.inc"

std::string_view PrimaryOrExtendedSubtag(std::string_view language) {
  const size_t firstEnd = language.find('-');
  const auto primary = language.substr(0, firstEnd);
  if (firstEnd != std::string_view::npos && primary.size() <= 3) {
    const auto remaining = language.substr(firstEnd + 1);
    const auto extended = remaining.substr(0, remaining.find('-'));
    if (extended.size() == 3 && std::all_of(extended.begin(), extended.end(), IsAsciiLetter)) {
      return extended;
    }
  }
  return primary;
}

/// Find the registered OpenType language candidates for a primary or extended subtag.
LanguageTags PrimaryLanguageTags(std::string_view language) {
  const auto primary = PrimaryOrExtendedSubtag(language);
  LanguageTags tags{};
  if (primary.size() != 2 && primary.size() != 3) {
    return tags;
  }
  const uint32_t key = PackTag(primary);
  const auto less = [key](const auto& value) { return value.language < key; };
  const auto matches = primary.size() == 2 ? std::span<const LangTag>(ot_languages2)
                                           : std::span<const LangTag>(ot_languages3);
  auto it = std::partition_point(matches.begin(), matches.end(), less);
  for (size_t i = 0; i < tags.size() && it != matches.end() && it->language == key; ++i, ++it) {
    tags[i] = it->tag;
  }
  if (primary.size() == 3 && tags.front() == 0) {
    const auto* range =
        std::partition_point(std::begin(ot_languages3_multi), std::end(ot_languages3_multi), less);
    if (range != std::end(ot_languages3_multi) && range->language == key) {
      std::copy_n(ot_languages3_multi_values + range->offset,
                  std::min(static_cast<size_t>(range->count), tags.size()), tags.begin());
    }
  }
  return tags;
}

std::optional<size_t> NormalizeLanguageTag(std::string_view value, std::span<char> normalized) {
  size_t length = 0;
  while (!value.empty()) {
    const size_t separator = value.find('-');
    const auto subtag = value.substr(0, separator);
    if (subtag.empty() || subtag.size() > 8 ||
        !std::all_of(subtag.begin(), subtag.end(), IsAsciiAlnum)) {
      return std::nullopt;
    }
    if (subtag.size() == 1) {
      break;  // Extensions and private-use subtags do not choose a GSUB language.
    }
    if (length != 0) {
      normalized[length++] = '-';
    }
    for (const char ch : subtag) {
      normalized[length++] = ch >= 'A' && ch <= 'Z' ? ch + ('a' - 'A') : ch;
    }
    if (separator == std::string_view::npos) {
      break;
    }
    value.remove_prefix(separator + 1);
  }
  return length;
}

/// A bounded BCP 47 tag maps to a finite set of registered OpenType language-system tags.
LanguageTags AuthoredLanguageTags(std::string_view value) {
  constexpr size_t kMaxLanguageBytes = 255;
  if (value.empty() || value.size() > kMaxLanguageBytes) {
    return {};
  }
  // The generated rules inspect short subtag prefixes. Keep trailing zero padding.
  std::array<char, kMaxLanguageBytes + 5> normalized{};
  const auto length = NormalizeLanguageTag(value, normalized);
  if (!length) {
    return {};
  }
  const char* start = normalized.data();
  if (const auto index = ComplexLanguageIndex(start, start + *length)) {
    return kComplexLanguageOutcomes[index];
  }
  return PrimaryLanguageTags(std::string_view(start, *length));
}

std::optional<LanguageTags> AuthoredLanguage(Registry& registry, Entity entity) {
  if (const auto* attrs = registry.try_get<donner::components::AttributesComponent>(entity)) {
    if (auto value =
            attrs->getAttribute(xml::XMLQualifiedNameRef(RcString("xml"), RcString("lang")))) {
      return AuthoredLanguageTags(*value);
    }
  }
  return std::nullopt;
}

LanguageTags InheritedLanguage(Registry& registry, Entity entity) {
  while (entity != entt::null) {
    if (auto language = AuthoredLanguage(registry, entity)) {
      return *language;
    }
    const auto* tree = registry.try_get<donner::components::TreeComponent>(entity);
    entity = tree ? tree->parent() : entt::null;
  }
  return {};
}

size_t countCodepoints(std::string_view utf8) {
  size_t count = 0;
  while (!utf8.empty()) {
    const auto [codepoint, length] = Utf8::NextCodepoint(utf8);
    utf8.remove_prefix(static_cast<size_t>(length));
    count += !IsBidiControlCodepoint(codepoint);
  }
  return count;
}

bool hasXmlSpacePreserve(Registry& registry, Entity entity) {
  while (entity != entt::null) {
    if (const auto* attrs = registry.try_get<donner::components::AttributesComponent>(entity)) {
      if (auto v =
              attrs->getAttribute(xml::XMLQualifiedNameRef(RcString("xml"), RcString("space")));
          v.has_value()) {
        return v.value() == "preserve";
      }
    }
    const auto* tree = registry.try_get<donner::components::TreeComponent>(entity);
    if (!tree) {
      break;
    }
    entity = tree->parent();
  }
  return false;
}

std::string NormalizeSegmentBreaks(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  bool previousCarriageReturn = false;
  for (char c : text) {
    if (c != '\n' || !previousCarriageReturn) {
      out.push_back(c == '\r' ? '\n' : c);
    }
    previousCarriageReturn = c == '\r';
  }
  return out;
}

RcString CollapseSpaces(std::string_view text, bool preserveBreaks) {
  std::string out;
  out.reserve(text.size());
  bool previousSpace = false;
  for (char c : text) {
    if (c == '\n' && preserveBreaks) {
      if (!out.empty() && out.back() == ' ') {
        out.pop_back();
      }
      out.push_back(c);
      previousSpace = true;
    } else if (c == '\t' || c == '\n' || c == ' ') {
      if (!previousSpace) {
        out.push_back(' ');
      }
      previousSpace = true;
    } else {
      out.push_back(c);
      previousSpace = false;
    }
  }
  return RcString(out);
}

RcString collapseTextWhitespace(std::string_view text, WhiteSpace mode, bool legacyPreserve) {
  if (legacyPreserve) {
    std::string out(text);
    for (char& c : out) {
      if (c == '\t' || c == '\n' || c == '\r') {
        c = ' ';
      }
    }
    return RcString(out);
  }
  const std::string normalized = NormalizeSegmentBreaks(text);
  return PreservesSpaces(mode) ? RcString(normalized)
                               : CollapseSpaces(normalized, PreservesSegmentBreaks(mode));
}

void removeLeadingSpace(RcString& text) {
  if (!text.empty() && text.data()[0] == ' ') {
    text = RcString(text.data() + 1, text.size() - 1);
  }
}

void removeTrailingSpace(RcString& text) {
  if (!text.empty() && text.data()[text.size() - 1] == ' ') {
    text = RcString(text.data(), text.size() - 1);
  }
}

/// Returns true when the element declares somewhere for its glyphs to be placed, either inline
/// geometry from `path` or a reference through `href`. An element declaring neither renders
/// nothing.
bool hasTextPathGeometrySource(const TextPathComponent& textPath) {
  return (textPath.inlinePath && !textPath.inlinePath->empty()) || !textPath.href.empty();
}

/// Resolves the effective authored `path-length` on a `<textPath>` target geometry element.
std::optional<double> resolveTargetPathLength(EntityHandle targetHandle) {
  if (!targetHandle) {
    return std::nullopt;
  }
  if (const auto* style = targetHandle.try_get<ComputedStyleComponent>();
      style && style->properties()) {
    return ResolveAuthorPathLength(targetHandle, targetHandle, *style->properties());
  }
  return AuthoredPathLength(*targetHandle.registry(), targetHandle.entity());
}

/// Scales a non-percentage `startOffset` by `actualLength / authoredPathLength` per SVG 2 §9.6.2.
double applyPathLengthToStartOffset(double offsetPx, bool usesPercentage,
                                    std::optional<double> authoredPathLength, double actualLength) {
  // Zero stays zero, also when the scale below overflows.
  if (!authoredPathLength.has_value() || usesPercentage || actualLength <= 0.0 || offsetPx == 0.0) {
    return offsetPx;
  }
  if (*authoredPathLength > 0.0) {
    return offsetPx * (actualLength / *authoredPathLength);
  }
  // No text is placed at an infinite offset. A finite one past the end would wrap on a closed path,
  // and long text could reach back onto an open one.
  return std::copysign(std::numeric_limits<double>::infinity(), offsetPx);
}

/// Resolves `startOffset` against the span's already-resolved path, where a percentage is a
/// fraction of that path's total length and non-percentage lengths are calibrated by
/// \p authoredPathLength.
void applyStartOffset(Registry& registry, Entity textPathEntity, const TextPathComponent& textPath,
                      std::optional<double> authoredPathLength,
                      ComputedTextComponent::TextSpan& span) {
  const auto recipe = ContextualLengthFor(registry, textPathEntity, "startOffset");
  auto* budget = registry.ctx().find<AnimationResourceBudget>();
  if (recipe && budget && budget->reserveContextualWork(recipe->evaluationWork)) {
    const auto measured = span.pathSpline->measure(budget->remainingContextualWork());
    if (budget->reserveContextualWork(measured.measurementWorkUnits()) && measured.valid()) {
      AnimationValueContext context;
      context.viewBox = Box2d::FromXYWH(0, 0, measured.pathLength(), measured.pathLength());
      context.extent = Lengthd::Extent::X;
      const Lengthd offset =
          SampleContextualLengthRecipe(*recipe, textPath.startOffset.value_or(Lengthd()), context)
              .value_or(textPath.startOffset.value_or(Lengthd()));
      const double rawPx = offset.toPixels(context.viewBox, context.fontMetrics, context.extent);
      span.pathStartOffset = applyPathLengthToStartOffset(
          rawPx, offset.usesPercentage(), authoredPathLength, measured.pathLength());
      return;
    }
  }
  if (!textPath.startOffset) {
    return;
  }

  const double actualLength = span.pathSpline->pathLength();
  if (textPath.startOffset->usesPercentage()) {
    span.pathStartOffset = textPath.startOffset->toPixels(
        Box2d::FromXYWH(0, 0, actualLength, actualLength), FontMetrics(), Lengthd::Extent::X);
  } else {
    const double rawPx =
        textPath.startOffset->toPixels(Box2d({0, 0}, {0, 0}), FontMetrics(), Lengthd::Extent::X);
    span.pathStartOffset = applyPathLengthToStartOffset(rawPx, /*usesPercentage=*/false,
                                                        authoredPathLength, actualLength);
  }
}

const Path* ResolveReferencedTextPathSpline(EntityHandle handle, Path& parsedScratch) {
  if (const auto* computedPath = handle.try_get<ComputedPathComponent>()) {
    return &computedPath->spline;
  }
  const auto* pathComponent = handle.try_get<PathComponent>();
  if (!pathComponent) {
    return nullptr;
  }
  const auto* animatedPath = handle.try_get<AnimatedPathComponent>();
  if (pathComponent->splineOverride.has_value() && !animatedPath) {
    parsedScratch = *pathComponent->splineOverride;
    return &parsedScratch;
  }
  const std::optional<RcString> actualD =
      animatedPath ? std::optional<RcString>(animatedPath->d) : pathComponent->d.get();
  if (!actualD.has_value() || actualD->empty()) {
    return nullptr;
  }
  auto maybePath = parser::PathParser::Parse(*actualD);
  if (!maybePath.hasResult()) {
    return nullptr;
  }
  parsedScratch = std::move(maybePath.result());
  return &parsedScratch;
}

Path TransformTextPathSpline(const Path& spline, const Transform2d& textRootFromPath) {
  const auto& srcPoints = spline.points();
  const auto& srcCommands = spline.commands();
  PathBuilder builder;
  for (const auto& cmd : srcCommands) {
    switch (cmd.verb) {
      case Path::Verb::MoveTo:
        builder.moveTo(textRootFromPath.transformPosition(srcPoints[cmd.pointIndex]));
        break;
      case Path::Verb::LineTo:
        builder.lineTo(textRootFromPath.transformPosition(srcPoints[cmd.pointIndex]));
        break;
      case Path::Verb::QuadTo:
        builder.quadTo(textRootFromPath.transformPosition(srcPoints[cmd.pointIndex]),
                       textRootFromPath.transformPosition(srcPoints[cmd.pointIndex + 1]));
        break;
      case Path::Verb::CurveTo:
        builder.curveTo(textRootFromPath.transformPosition(srcPoints[cmd.pointIndex]),
                        textRootFromPath.transformPosition(srcPoints[cmd.pointIndex + 1]),
                        textRootFromPath.transformPosition(srcPoints[cmd.pointIndex + 2]));
        break;
      case Path::Verb::ClosePath: builder.closePath(); break;
    }
  }
  return builder.build();
}

/// Resolves the geometry a \ref xml_textPath places glyphs on, in the textPath element's own user
/// space, or an empty result when the element names no usable geometry.
std::optional<Path> resolveTextPathGeometry(Registry& registry, const TextPathComponent& textPath) {
  // The `path` attribute wins over `href` when it parsed to geometry; its coordinates are already
  // in the textPath element's user space, so no referenced-element transform applies.
  if (textPath.inlinePath && !textPath.inlinePath->empty()) {
    return *textPath.inlinePath;
  }

  if (textPath.href.empty()) {
    return std::nullopt;
  }

  const auto resolved = Reference(textPath.href).resolve(registry);
  if (!resolved || !resolved->handle) {
    return std::nullopt;
  }

  // TODO(jwm): Resolve dependency cycle with ShapeSystem so that we don't need to re-parse the path
  // data here.
  Path parsedSpline;
  const Path* spline = ResolveReferencedTextPathSpline(resolved->handle, parsedSpline);
  if (!spline || spline->empty()) {
    return std::nullopt;
  }

  // The referenced path is treated as if it were defined in the textPath user space. Its own
  // pivoted transform applies there, while transforms on its original ancestors do not.
  const Transform2d textRootFromPath =
      LayoutSystem().getEntityFromParentTransform(resolved->handle);
  if (!textRootFromPath.isIdentity()) {
    return TransformTextPathSpline(*spline, textRootFromPath);
  }

  return *spline;
}

/// Resolves the geometry and start offset a \ref xml_textPath places glyphs on, leaving \p span
/// unchanged when no usable geometry exists.
void resolveTextPath(Registry& registry, Entity textPathEntity, const TextPathComponent& textPath,
                     ComputedTextComponent::TextSpan& span) {
  EntityHandle targetHandle;
  if (textPath.inlinePath && !textPath.inlinePath->empty()) {
    registry.remove<TextPathLaidOutTargetComponent>(textPathEntity);
  } else {
    const std::optional<ResolvedReference> target =
        textPath.href.empty() ? std::nullopt : Reference(textPath.href).resolve(registry);
    if (target) {
      targetHandle = target->handle;
    }
    registry.emplace_or_replace<TextPathLaidOutTargetComponent>(
        textPathEntity, target ? target->handle.entity() : Entity(entt::null));
  }
  std::optional<Path> geometry = resolveTextPathGeometry(registry, textPath);
  if (!geometry) {
    return;
  }

  // `side="right"` puts glyphs on the other side of the path, which is the same as travelling the
  // path backwards: glyphs face the opposite way and `startOffset` counts from what was the end.
  span.pathSpline =
      textPath.side == TextPathSide::Right ? geometry->reversed() : std::move(*geometry);
  span.textPathMethod = textPath.method;
  applyStartOffset(registry, textPathEntity, textPath, resolveTargetPathLength(targetHandle), span);
}

/// Find the textPath entity that applies to the given entity.
/// Sets \p outInvalidNesting to true if the entity is inside a nested (invalid) textPath
/// whose content should be hidden.
Entity findApplicableTextPathEntity(Registry& registry, Entity entity, bool& outInvalidNesting) {
  outInvalidNesting = false;
  Entity current = entity;
  while (current != entt::null) {
    if (registry.any_of<TextPathComponent>(current)) {
      const auto* tree = registry.try_get<donner::components::TreeComponent>(current);
      if (tree && tree->parent() != entt::null &&
          registry.any_of<TextRootComponent>(tree->parent())) {
        return current;
      }
      // Found a textPath but it's not a direct child of <text> - invalid nesting.
      // Content inside should be hidden per SVG spec.
      outInvalidNesting = true;
      return entt::null;
    }

    const auto* tree = registry.try_get<donner::components::TreeComponent>(current);
    if (!tree) {
      break;
    }
    current = tree->parent();
  }

  return entt::null;
}

}  // namespace

namespace {

bool CanCollectTextSpan(EntityHandle handle) {
  return handle.all_of<TextComponent, TextPositioningComponent>() &&
         HasSvgNamespace(*handle.registry(), handle.entity());
}

struct PendingTextSpan {
  EntityHandle handle;
  RcString text;
  bool applyElementPositioning;
  size_t depth;
  bool preserveSpaces;
  WhiteSpace whiteSpace;
  bool hidden = false;
  LanguageTags languageTags{};
};

bool IsHiddenByStyle(EntityHandle handle) {
  const auto* style = handle.try_get<ComputedStyleComponent>();
  return style && style->properties() &&
         style->properties()->display.get().value() == Display::None;
}

bool IsHiddenByConditionalProcessing(EntityHandle handle,
                                     const ConditionalProcessingContext& context) {
  const auto* conditional = handle.try_get<ConditionalProcessingComponent>();
  return conditional && !EvaluateConditionalProcessing(*conditional, context);
}

bool IsHiddenTextPath(EntityHandle handle) {
  const auto* textPath = handle.try_get<TextPathComponent>();
  if (!textPath) {
    return false;
  }

  if (!hasTextPathGeometrySource(*textPath)) {
    return true;
  }

  const auto* tree = handle.try_get<donner::components::TreeComponent>();
  return !tree || tree->parent() == entt::null ||
         !handle.registry()->any_of<TextRootComponent>(tree->parent());
}

}  // namespace

bool IsTextHidden(EntityHandle handle, bool parentHidden,
                  const ConditionalProcessingContext& context) {
  if (parentHidden || IsHiddenByStyle(handle)) {
    return true;
  }

  if (IsHiddenByConditionalProcessing(handle, context)) {
    return true;
  }

  return IsHiddenTextPath(handle);
}

namespace {

void TrimLeadingPendingSpace(std::vector<PendingTextSpan>& pendingSpans) {
  for (PendingTextSpan& span : pendingSpans) {
    if (span.text.empty()) {
      continue;
    }

    if (span.preserveSpaces) {
      break;
    }

    removeLeadingSpace(span.text);
    if (!span.text.empty()) {
      break;
    }
  }
}

void TrimTrailingPendingSpace(std::vector<PendingTextSpan>& pendingSpans) {
  for (auto it = pendingSpans.rbegin(); it != pendingSpans.rend(); ++it) {
    if (it->text.empty()) {
      continue;
    }

    if (it->preserveSpaces) {
      break;
    }

    removeTrailingSpace(it->text);
    if (!it->text.empty()) {
      break;
    }
  }
}

void UpdateLastVisibleSpan(const PendingTextSpan& span, size_t index,
                           std::optional<size_t>& lastNonEmpty) {
  if (span.hidden) {
    lastNonEmpty = std::nullopt;
  } else if (!span.text.empty()) {
    lastNonEmpty = index;
  }
}

bool HasCollapsibleBoundary(const PendingTextSpan& current, const PendingTextSpan& next) {
  if (next.text.empty() || next.hidden || next.preserveSpaces) {
    return false;
  }

  const bool currentEndsWithSpace =
      !current.text.empty() && current.text.data()[current.text.size() - 1] == ' ';
  const bool nextStartsWithSpace = next.text.data()[0] == ' ';
  return currentEndsWithSpace && nextStartsWithSpace;
}

void CollapsePendingBoundary(PendingTextSpan& current, PendingTextSpan& next) {
  if (!HasCollapsibleBoundary(current, next)) {
    return;
  }

  // CSS Text 3 section 4.1.1: a collapsible space that follows another one is removed, even
  // across element boundaries. At a textPath end this keeps the textPath's trailing space on the
  // path, so the text after it starts at the path's end point, as Chrome renders it.
  removeLeadingSpace(next.text);
}

void CollapseAdjacentPendingSpaces(std::vector<PendingTextSpan>& pendingSpans) {
  std::optional<size_t> lastNonEmpty;
  for (size_t i = 0; i + 1 < pendingSpans.size(); ++i) {
    UpdateLastVisibleSpan(pendingSpans[i], i, lastNonEmpty);
    if (!lastNonEmpty) {
      continue;
    }

    CollapsePendingBoundary(pendingSpans[*lastNonEmpty], pendingSpans[i + 1]);
  }
}

void TrimBeforeBreak(std::vector<PendingTextSpan>& spans, size_t index) {
  for (size_t j = index; j > 0;) {
    auto& previous = spans[--j];
    if (previous.hidden || previous.preserveSpaces) {
      break;
    }
    removeTrailingSpace(previous.text);
    if (!previous.text.empty()) {
      break;
    }
  }
}

void TrimAfterBreak(std::vector<PendingTextSpan>& spans, size_t index) {
  for (size_t j = index + 1; j < spans.size(); ++j) {
    auto& next = spans[j];
    if (next.hidden || next.preserveSpaces) {
      break;
    }
    removeLeadingSpace(next.text);
    if (!next.text.empty()) {
      break;
    }
  }
}

void NormalizePendingSpaces(std::vector<PendingTextSpan>& pendingSpans) {
  for (size_t i = 0; i < pendingSpans.size(); ++i) {
    const auto& span = pendingSpans[i];
    if (span.text.empty() || span.hidden) {
      continue;
    }
    if (span.text.data()[0] == '\n') {
      TrimBeforeBreak(pendingSpans, i);
    }
    if (span.text.data()[span.text.size() - 1] == '\n') {
      TrimAfterBreak(pendingSpans, i);
    }
  }
  TrimLeadingPendingSpace(pendingSpans);
  CollapseAdjacentPendingSpaces(pendingSpans);
  TrimTrailingPendingSpace(pendingSpans);
}

Entity TextParent(Registry& registry, Entity entity) {
  const auto* tree = registry.try_get<donner::components::TreeComponent>(entity);
  return tree ? tree->parent() : entt::null;
}

size_t TextDepth(Registry& registry, Entity entity, size_t& steps) {
  size_t depth = 0;
  for (; entity != entt::null; entity = TextParent(registry, entity)) {
    ++depth;
    ++steps;
  }
  return depth;
}

/// White-space policy of the nearest common ancestor of \p first and \p second, found by lifting
/// the deeper entity to the other's depth and then stepping both up together.
WhiteSpace CommonAncestorWhiteSpace(Registry& registry, Entity first, Entity second,
                                    size_t& steps) {
  size_t firstDepth = TextDepth(registry, first, steps);
  size_t secondDepth = TextDepth(registry, second, steps);
  for (; firstDepth > secondDepth; --firstDepth, ++steps) {
    first = TextParent(registry, first);
  }
  for (; secondDepth > firstDepth; --secondDepth, ++steps) {
    second = TextParent(registry, second);
  }
  while (first != second) {
    first = TextParent(registry, first);
    second = TextParent(registry, second);
    ++steps;
  }
  if (first == entt::null) {
    return WhiteSpace::Normal;
  }
  const auto* style = registry.try_get<ComputedStyleComponent>(first);
  return style && style->properties() ? style->properties()->whiteSpace.getOr(WhiteSpace::Normal)
                                      : WhiteSpace::Normal;
}

void ResolveSpanWhitespaceBoundaries(Registry& registry, ComputedTextComponent& text) {
  text.boundaryAncestorSteps = 0;
  std::optional<size_t> previous;
  for (size_t i = 0; i < text.spans.size(); ++i) {
    auto& span = text.spans[i];
    if (span.text.empty() || span.hidden) {
      continue;
    }
    if (previous) {
      auto& before = text.spans[*previous];
      before.boundaryWhiteSpace = CommonAncestorWhiteSpace(
          registry, before.sourceEntity, span.sourceEntity, text.boundaryAncestorSteps);
    }
    previous = i;
  }
}

class ComputedTextBuilder {
public:
  ComputedTextBuilder(EntityHandle rootHandle, ComputedTextComponent& computed)
      : registry_(*rootHandle.registry()), rootHandle_(rootHandle), computed_(computed) {}

  void build() {
    computed_.spans.clear();
    computed_.textLengthOwnerFontSizes.clear();
    computed_.ownerSpanRanges.clear();
    computed_.positioningListProbes = 0;

    collectConditionalProcessingContext();
    collectSpans(rootHandle_, 0, false, InheritedLanguage(registry_, rootHandle_.entity()));
    NormalizePendingSpaces(pendingSpans_);
    materializeSpans();
    ResolveSpanWhitespaceBoundaries(registry_, computed_);
  }

private:
  using LengthList = SmallVector<Lengthd, 1>;
  using LengthListMember = LengthList TextPositioningComponent::*;

  void collectConditionalProcessingContext() {
    userLanguages_ = {RcString("en")};
    supportedExtensions_.clear();
    if (registry_.ctx().contains<SVGDocumentContext>()) {
      const auto& documentContext = registry_.ctx().get<SVGDocumentContext>();
      userLanguages_ = documentContext.userLanguages;
      supportedExtensions_ = documentContext.supportedExtensions;
    }
  }

  void collectSpans(EntityHandle handle, size_t depth, bool parentHidden,
                    LanguageTags inheritedLanguage) {
    if (!CanCollectTextSpan(handle)) {
      return;
    }

    if (depth > 0 && handle.all_of<TextRootComponent>()) {
      return;
    }

    const size_t firstSpan = pendingSpans_.size();
    recordOwnerFontSize(handle);
    const bool isHidden = IsTextHidden(handle, parentHidden,
                                       ConditionalProcessingContext{
                                           .userLanguages = userLanguages_,
                                           .supportedExtensions = supportedExtensions_,
                                       });
    const auto language = AuthoredLanguage(registry_, handle.entity()).value_or(inheritedLanguage);
    emitTextChunks(handle, depth, isHidden, language);
    computed_.ownerSpanRanges[handle.entity()] = {firstSpan, pendingSpans_.size()};
  }

  void recordOwnerFontSize(EntityHandle handle) {
    const auto* style = handle.try_get<ComputedStyleComponent>();
    if (style && style->properties()) {
      computed_.textLengthOwnerFontSizes.try_emplace(handle.entity(),
                                                     style->properties()->fontSize.get().value());
    }
  }

  void emitTextChunks(EntityHandle handle, size_t depth, bool isHidden, LanguageTags language) {
    const auto& text = handle.get<TextComponent>();
    const auto* style = handle.try_get<ComputedStyleComponent>();
    const auto* property =
        style && style->properties() ? &style->properties()->whiteSpace : nullptr;
    const WhiteSpace mode = property ? property->getOr(WhiteSpace::Normal) : WhiteSpace::Normal;
    const bool legacyPreserve =
        (!property || !property->isSpecified()) && hasXmlSpacePreserve(registry_, handle.entity());
    const bool preserveSpaces = legacyPreserve || PreservesSpaces(mode);
    size_t chunkBegin = 0;
    bool emittedFirstChunk = false;

    auto emitChunk = [&](const RcString& chunk) {
      if (!emittedFirstChunk || !chunk.empty()) {
        pendingSpans_.push_back(
            PendingTextSpan{handle, collapseTextWhitespace(chunk, mode, legacyPreserve),
                            !emittedFirstChunk, depth, preserveSpaces, mode, isHidden, language});
        emittedFirstChunk = true;
      }
    };

    if (text.textChunks.empty()) {
      emitChunk(text.text);
    }
    ForAllChildrenSplittingText(handle, [&](EntityHandle child) {
      const size_t chunkEnd = FirstChunkAfterChild(text, child, chunkBegin);
      emitChunk(JoinTextChunks(text, chunkBegin, chunkEnd));
      collectSpans(child, depth + 1, isHidden, language);
      chunkBegin = chunkEnd;
    });
    emitChunk(JoinTextChunks(text, chunkBegin, text.textChunks.size()));
  }

  /// One element on the path from the text root to the span being materialized.
  struct SpanAncestor {
    Entity entity;
    /// Characters already emitted by visible spans inside this element's subtree.
    size_t charOffset = 0;
  };

  /// Makes \ref spanAncestors_ the path from the text root to \p handle, keeping the character
  /// offsets of the elements both paths share. Spans arrive in document order, so an element that
  /// leaves the path is never entered again and its offset can be dropped.
  void enterSpanAncestors(EntityHandle handle) {
    leafFirstScratch_.clear();
    Entity current = handle.entity();
    while (current != entt::null) {
      leafFirstScratch_.push_back(current);
      if (registry_.any_of<TextRootComponent>(current)) {
        break;
      }
      const auto* tree = registry_.try_get<donner::components::TreeComponent>(current);
      if (!tree) {
        break;
      }
      current = tree->parent();
    }

    const size_t depth = leafFirstScratch_.size();
    size_t shared = 0;
    while (shared < spanAncestors_.size() && shared < depth &&
           spanAncestors_[shared].entity == leafFirstScratch_[depth - 1 - shared]) {
      ++shared;
    }
    spanAncestors_.erase(spanAncestors_.begin() + static_cast<std::ptrdiff_t>(shared),
                         spanAncestors_.end());
    for (size_t i = shared; i < depth; ++i) {
      spanAncestors_.push_back(SpanAncestor{leafFirstScratch_[depth - 1 - i]});
    }
    computed_.positioningListProbes += depth;
  }

  /// Positioning lists authored on \p entity, or null for a `<textPath>`, which has none.
  const TextPositioningComponent* authoredPositioning(Entity entity) const {
    return registry_.any_of<TextPathComponent>(entity)
               ? nullptr
               : registry_.try_get<TextPositioningComponent>(entity);
  }

  /// Fills one positioning list for the current span. Each character takes its value from the
  /// nearest ancestor whose authored list still has an entry for it. An ancestor's list covers a
  /// prefix of the span, so one pass over the ancestors visits each character once.
  void fillPositionList(LengthListMember member, SmallVector<std::optional<Lengthd>, 1>& values,
                        SmallVector<Entity, 1>& owners) const {
    const size_t charCount = values.size();
    size_t filled = 0;
    for (auto it = spanAncestors_.rbegin(); it != spanAncestors_.rend() && filled < charCount;
         ++it) {
      ++computed_.positioningListProbes;
      const TextPositioningComponent* positioning = authoredPositioning(it->entity);
      if (!positioning) {
        continue;
      }
      const auto& authored = positioning->*member;
      if (it->charOffset >= authored.size()) {
        continue;
      }
      const size_t covered = std::min(charCount, authored.size() - it->charOffset);
      for (size_t charIndex = filled; charIndex < covered; ++charIndex) {
        values[charIndex] = authored[it->charOffset + charIndex];
        owners[charIndex] = it->entity;
      }
      filled = std::max(filled, covered);
    }
  }

  void populatePositionLists(size_t charCount, ComputedTextComponent::TextSpan& span) const {
    span.xList.resize(charCount);
    span.yList.resize(charCount);
    span.dxList.resize(charCount);
    span.dyList.resize(charCount);
    span.xListOwners.resize(charCount);
    span.yListOwners.resize(charCount);
    span.dxListOwners.resize(charCount);
    span.dyListOwners.resize(charCount);
    std::fill(span.xListOwners.begin(), span.xListOwners.end(), entt::null);
    std::fill(span.yListOwners.begin(), span.yListOwners.end(), entt::null);
    std::fill(span.dxListOwners.begin(), span.dxListOwners.end(), entt::null);
    std::fill(span.dyListOwners.begin(), span.dyListOwners.end(), entt::null);
    fillPositionList(&TextPositioningComponent::x, span.xList, span.xListOwners);
    fillPositionList(&TextPositioningComponent::y, span.yList, span.yListOwners);
    fillPositionList(&TextPositioningComponent::dx, span.dxList, span.dxListOwners);
    fillPositionList(&TextPositioningComponent::dy, span.dyList, span.dyListOwners);
  }

  /// Resolves rotations from the nearest authored list, indexed across that element's subtree.
  void resolveInheritedRotations(size_t charCount, SmallVector<double, 1>& rotations) const {
    for (auto it = spanAncestors_.rbegin(); it != spanAncestors_.rend(); ++it) {
      const TextPositioningComponent* positioning = authoredPositioning(it->entity);
      if (!positioning || positioning->rotateDegrees.empty()) {
        continue;
      }
      const auto& values = positioning->rotateDegrees;
      const size_t startIndex = std::min(it->charOffset, values.size() - 1);
      const size_t valueCount = std::min(charCount, values.size() - startIndex);
      for (size_t ci = 0; ci < valueCount; ++ci) {
        rotations.push_back(values[startIndex + ci]);
      }
      return;
    }
  }

  void populateRotations(const TextPositioningComponent& positioning, bool applyPositioning,
                         size_t charCount, ComputedTextComponent::TextSpan& span) const {
    if (applyPositioning && !positioning.rotateDegrees.empty()) {
      span.rotateList.assign(positioning.rotateDegrees.begin(), positioning.rotateDegrees.end());
      return;
    }

    resolveInheritedRotations(charCount, span.rotateList);
  }

  void advanceSubtreeOffsets(size_t charCount) {
    for (SpanAncestor& ancestor : spanAncestors_) {
      ancestor.charOffset += charCount;
    }
  }

  void populateTextPath(EntityHandle handle, ComputedTextComponent::TextSpan& span) {
    bool invalidTextPathNesting = false;
    const Entity textPathEntity =
        findApplicableTextPathEntity(registry_, handle.entity(), invalidTextPathNesting);
    if (textPathEntity != entt::null) {
      const auto& textPath = registry_.get<TextPathComponent>(textPathEntity);
      resolveTextPath(registry_, textPathEntity, textPath, span);
      if (!span.pathSpline) {
        // textPath href could not be resolved - mark as failed so glyphs are hidden.
        span.textPathFailed = true;
      } else {
        span.textPathSourceEntity = textPathEntity;
      }
    } else if (invalidTextPathNesting) {
      // Content inside a nested (invalid) textPath - hide glyphs.
      span.textPathFailed = true;
    }
  }

  void appendVisibleSpan(const PendingTextSpan& pending) {
    ComputedTextComponent::TextSpan span;
    span.text = pending.text;
    span.openTypeLanguageTags = pending.languageTags;
    span.whiteSpace = pending.whiteSpace;
    span.preservesSpaces = pending.preserveSpaces;
    span.start = 0;
    span.end = static_cast<std::size_t>(pending.text.size());

    const bool isTextPath = pending.handle.all_of<TextPathComponent>();
    const bool applyPositioning = pending.applyElementPositioning && !isTextPath;
    const size_t charCount = countCodepoints(pending.text);
    enterSpanAncestors(pending.handle);
    populatePositionLists(charCount, span);
    span.startsNewChunk = !isTextPath && !span.xList.empty() &&
                          (span.xList.front().has_value() || span.yList.front().has_value());

    const auto& positioning = pending.handle.get<TextPositioningComponent>();
    populateRotations(positioning, applyPositioning, charCount, span);
    advanceSubtreeOffsets(charCount);

    span.sourceEntity = pending.handle.entity();
    populateTextPath(pending.handle, span);
    computed_.spans.push_back(std::move(span));
  }

  void appendHiddenSpan(const PendingTextSpan& pending) {
    ComputedTextComponent::TextSpan span;
    span.text = pending.text;
    span.start = 0;
    span.end = static_cast<std::size_t>(pending.text.size());
    span.sourceEntity = pending.handle.entity();
    span.hidden = true;
    computed_.spans.push_back(std::move(span));
  }

  void materializeSpans() {
    for (const PendingTextSpan& pending : pendingSpans_) {
      if (pending.hidden) {
        appendHiddenSpan(pending);
      } else {
        appendVisibleSpan(pending);
      }
    }
  }

  Registry& registry_;
  EntityHandle rootHandle_;
  ComputedTextComponent& computed_;
  std::vector<SpanAncestor> spanAncestors_;  //!< Text root first, current span's element last.
  std::vector<Entity> leafFirstScratch_;     //!< Reused by \ref enterSpanAncestors.
  std::vector<PendingTextSpan> pendingSpans_;
  std::vector<RcString> userLanguages_;
  std::vector<RcString> supportedExtensions_;
};

}  // namespace

void TextSystem::instantiateAllComputedComponents(Registry& registry,
                                                  ParseWarningSink& warningSink) {
  auto view = registry.view<TextRootComponent, TextComponent, TextPositioningComponent>();
  for (auto entity : view) {
    instantiateComputedComponent(EntityHandle(registry, entity), warningSink);
  }
}

void TextSystem::instantiateComputedComponent(EntityHandle rootHandle,
                                              ParseWarningSink& warningSink) {
  Registry& registry = *rootHandle.registry();
  UTILS_RELEASE_ASSERT(
      (rootHandle.all_of<TextRootComponent, TextComponent, TextPositioningComponent>()));

  auto& computed = registry.get_or_emplace<ComputedTextComponent>(rootHandle.entity());
  ComputedTextBuilder(rootHandle, computed).build();
}

}  // namespace donner::svg::components
