#pragma once
/// @file
/// Read-only analysis of which nodes reference a gradient and of the paint an editor selection
/// shows. Paint editing uses this to decide whether an edit may change a gradient in place.

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <ostream>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "donner/base/EcsRegistry.h"
#include "donner/css/Color.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/SVGElement.h"
#include "donner/svg/graph/Reference.h"

namespace donner::editor {

/// Paint property that an edit applies to.
enum class PaintProperty : std::uint8_t {
  Fill,    ///< The `fill` property.
  Stroke,  ///< The `stroke` property.
};

/// CSS name of \p property, `fill` or `stroke`.
[[nodiscard]] std::string_view PaintPropertyName(PaintProperty property);

/// Whether \p element is an animation element (`<animate>`, `<set>`, `<animateTransform>`, or
/// `<animateMotion>`).
[[nodiscard]] bool IsAnimationElement(const svg::SVGElement& element);

/// Output the CSS name of \p property.
std::ostream& operator<<(std::ostream& os, PaintProperty property);

/// How a node names a gradient.
enum class GradientReferenceKind : std::uint8_t {
  PresentationAttribute,  ///< A `fill` or `stroke` attribute.
  InlineStyle,            ///< A declaration in the element's `style` attribute.
  StyleRule,              ///< A declaration in a `<style>` rule matching the element.
  Href,                   ///< Another gradient's `href` template reference.
  Animation,              ///< A value of an `<animate>` or `<set>` element.
};

/// Output the name of \p kind.
std::ostream& operator<<(std::ostream& os, GradientReferenceKind kind);

/**
 * One user of a gradient: a (node, property) pair that references it.
 *
 * A user counts whether or not it renders, so references inside hidden layers, `display:none`
 * subtrees, `<defs>`, symbols and markers are all users. Every declaration counts, including one
 * that loses the cascade. References that cannot be attributed to one element, such as a
 * stylesheet rule that matches nothing now, are reported by \ref PaintServerUsageIndex::pinned
 * instead.
 */
struct GradientUser {
  svg::SVGElement element;                ///< Node that holds the reference.
  GradientReferenceKind kind;             ///< Where the reference is written.
  std::optional<PaintProperty> property;  ///< Paint property, absent for an `href` reference.
  svg::SVGElement gradient;               ///< Gradient that the reference names directly.

  /// Output a readable description for test diagnostics.
  friend std::ostream& operator<<(std::ostream& os, const GradientUser& user);
};

/// Users of one gradient, and whether the list is known to be complete.
struct GradientUsers {
  std::vector<GradientUser> users;  ///< Users found, including those through `href` templates.
  bool complete = true;  ///< False after a reference cycle or an exhausted traversal budget.
};

/// The editor's edit target: the selected elements times one paint property.
struct PaintEditTarget {
  std::vector<svg::SVGElement> elements;         ///< Selected elements.
  PaintProperty property = PaintProperty::Fill;  ///< Active paint property.
};

/// Constant-time test of whether a gradient user is one of a \ref PaintEditTarget's own
/// (element, property) pairs. `href` and animation users are never part of a target.
class PaintEditTargetMembers {
public:
  /**
   * Index the elements of \p target.
   *
   * @param target Edit target.
   */
  explicit PaintEditTargetMembers(const PaintEditTarget& target);

  /// Whether \p user is one of the target's own (element, property) pairs.
  [[nodiscard]] bool contains(const GradientUser& user) const;

private:
  std::unordered_set<Entity> elements_;
  PaintProperty property_;
};

/**
 * Index of every gradient reference in a document, built by one bounded traversal.
 *
 * The index reads parsed attributes, parsed stylesheet rules, computed style and the parsed values
 * of animation elements; it never scans source text. Work is charged against the editor's focus
 * traversal budget, and an exhausted budget marks the index incomplete so callers treat every
 * gradient as having unknown users.
 *
 * The index describes the document at construction time. Rebuild it after the document changes.
 */
class PaintServerUsageIndex {
public:
  /**
   * Walk \p document and record every reference to a gradient element.
   *
   * @param document Document to index.
   */
  explicit PaintServerUsageIndex(const svg::SVGDocument& document);

  /**
   * Whether every reference is known: the traversal finished within its budget and the document
   * has no author stylesheet rules that the style queries cannot see, such as `@import`ed rules.
   */
  [[nodiscard]] bool complete() const { return complete_; }

  /// Entries examined in the reference tables' buckets by inserts and lookups so far, so a test can
  /// check that the work per reference does not grow with the number of references.
  [[nodiscard]] std::uint64_t referenceKeyProbesForTesting() const { return referenceKeyProbes_; }

  /// Property registries constructed to parse paint attribute values while building the index,
  /// so a test can check that parsing does not construct one per element.
  [[nodiscard]] std::uint64_t paintParseRegistriesForTesting() const {
    return paintParseRegistries_;
  }

  /// CSS component-value tokenizations performed while parsing paint attribute values during index
  /// construction, so a test can check that common paint attributes avoid retokenization.
  [[nodiscard]] std::uint64_t paintValueTokenizationsForTesting() const {
    return paintValueTokenizations_;
  }

  /**
   * Whether a same-document reference or visible stylesheet selector names \p id. A new element
   * given that id would start receiving the reference or matching the selector, so generated ids
   * must avoid it.
   *
   * @param id Element id, without `#`.
   */
  [[nodiscard]] bool namesUnavailableId(std::string_view id) const;

  /**
   * References that name \p gradient directly.
   *
   * @param gradient Gradient element.
   */
  [[nodiscard]] std::vector<GradientUser> directUsersOf(const svg::SVGElement& gradient) const;

  /**
   * Whether \p gradient is named by a reference that belongs to no single element: a stylesheet
   * declaration, which may match elements later (for example under `:hover`), a custom property
   * value that any `var()` paint may substitute, or an animated `href`. Editors must copy a pinned
   * gradient rather than edit it in place, and never remove it.
   *
   * @param gradient Gradient element.
   */
  [[nodiscard]] bool pinned(const svg::SVGElement& gradient) const;

  /**
   * References to any gradient held by \p element.
   *
   * @param element Element holding the references.
   */
  [[nodiscard]] std::vector<GradientUser> referencesFrom(const svg::SVGElement& element) const;

  /**
   * Users of \p gradient: its direct references plus, for each gradient that inherits from it
   * through `href`, that gradient's users. A reference cycle or an incomplete index makes the
   * result incomplete.
   *
   * @param gradient Gradient element.
   */
  [[nodiscard]] GradientUsers usersOf(const svg::SVGElement& gradient) const;

  /**
   * Resolve a same-document reference to an element seen by the traversal.
   *
   * @param reference Reference such as `#id`.
   * @return The element, or \c std::nullopt for external, missing or unindexed targets.
   */
  [[nodiscard]] std::optional<svg::SVGElement> resolve(const svg::Reference& reference) const;

  /// Gradients that one gradient inherits attributes and stops from.
  struct TemplateChain {
    std::vector<svg::SVGElement> gradients;  ///< The gradient, then each `href` target in order.
    bool external = false;  ///< True when an `href` in the chain points to another document.
    bool complete = true;   ///< False on a reference cycle or an incomplete index.
  };

  /**
   * The gradient chain that \p gradient inherits from through `href`.
   *
   * @param gradient Gradient element.
   */
  [[nodiscard]] TemplateChain templateChain(const svg::SVGElement& gradient) const;

  /**
   * Whether \p element declares \p property itself, through a presentation attribute, its
   * `style` attribute, or a matching stylesheet rule. Inherited values do not count.
   *
   * @param element Element to inspect.
   * @param property Paint property.
   */
  [[nodiscard]] bool declaresProperty(const svg::SVGElement& element, PaintProperty property) const;

  /**
   * Whether a stylesheet rule matching \p element declares \p property with `!important`, which
   * an inline style written by the editor cannot override.
   *
   * @param element Element to inspect.
   * @param property Paint property.
   */
  [[nodiscard]] bool hasImportantRule(const svg::SVGElement& element, PaintProperty property) const;

private:
  friend class PaintServerUsageIndexBuilder;

  /// One `fill` or `stroke` declaration of a stylesheet rule.
  struct RuleDeclaration {
    PaintProperty property;                   ///< Declared property.
    bool important = false;                   ///< Declared with `!important`.
    std::optional<svg::Reference> reference;  ///< Referenced paint server, if any.
    bool pendingSubstitution = false;         ///< Value depends on a custom property.
  };

  /// Stylesheet rules keyed by owning stylesheet and rule index.
  using RuleKey = std::pair<Entity, std::size_t>;

  /// Paint declarations of the author rules matching \p element.
  [[nodiscard]] std::vector<RuleDeclaration> matchedRuleDeclarations(
      const svg::SVGElement& element) const;

  /// Adds the entries in the bucket of \p key in \p table to the probe count.
  template <typename Table>
  void countReferenceKeyProbes(const Table& table, Entity key) const {
    if (table.bucket_count() != 0) {
      referenceKeyProbes_ += table.bucket_size(table.bucket(key));
    }
  }

  std::vector<GradientUser> references_;
  /// Indices into \ref references_ in document order, keyed by entity. One entry per key, so
  /// adding a user of a shared gradient does not scan the gradient's other users.
  std::unordered_map<Entity, std::vector<std::size_t>> referencesByGradient_;
  std::unordered_map<Entity, std::vector<std::size_t>> referencesByElement_;
  mutable std::uint64_t referenceKeyProbes_ = 0;
  std::uint64_t paintParseRegistries_ = 0;
  std::uint64_t paintValueTokenizations_ = 0;
  std::set<std::string, std::less<>> missingIds_;
  std::set<std::string, std::less<>> selectorIds_;
  std::set<std::string, std::less<>> caseInsensitiveSelectorIds_;
  std::unordered_set<Entity> pinned_;
  std::unordered_map<Entity, svg::SVGElement> elementsByEntity_;
  std::map<RuleKey, std::vector<RuleDeclaration>> rules_;
  bool complete_ = true;
};

/// Kind of paint the edit target currently shows.
enum class PaintKind : std::uint8_t {
  None,            ///< `none`.
  Solid,           ///< A solid color.
  LinearGradient,  ///< A `<linearGradient>`.
  RadialGradient,  ///< A `<radialGradient>`.
  Mixed,           ///< Target elements show different kinds of paint.
  ReadOnly,        ///< The paint cannot be edited through the target; see the reason.
};

/// Output the name of \p kind.
std::ostream& operator<<(std::ostream& os, PaintKind kind);

/// Why the target's paint is read-only.
enum class PaintReadOnlyReason : std::uint8_t {
  ImportantStyleRule,  ///< A stylesheet rule sets the property with `!important`.
  UseDefinition,       ///< The paint belongs to a `<use>` definition shared by every instance.
  ExternalReference,   ///< The paint or its gradient template lives in another document.
  UsersUnknown,        ///< The gradient's users could not be computed (reference cycle or budget).
  UnsupportedPaint,    ///< A pattern, context paint or other non-gradient paint server.
};

/// Output the name of \p reason.
std::ostream& operator<<(std::ostream& os, PaintReadOnlyReason reason);

/// Paint that one target element shows for the active property.
struct ElementPaint {
  svg::SVGElement element;                            ///< Target element.
  PaintKind kind = PaintKind::None;                   ///< Never \ref PaintKind::Mixed.
  std::optional<PaintReadOnlyReason> readOnlyReason;  ///< Set when kind is ReadOnly.
  std::optional<css::Color> color;                    ///< The color, for a solid paint.
  /// The gradient, for gradient kinds, gradients read-only because their users are unknown, and
  /// local gradients read-only because a template in their `href` chain is in another document.
  std::optional<svg::SVGElement> gradient;
};

/// Paint that the whole edit target shows for the active property.
struct TargetPaint {
  PaintKind kind = PaintKind::None;  ///< Common kind, Mixed, or ReadOnly if any element is.
  std::optional<PaintReadOnlyReason> readOnlyReason;  ///< First read-only reason found.
  std::vector<ElementPaint> elements;                 ///< Per-element paint, in target order.
  std::optional<svg::SVGElement> sharedGradient;      ///< Gradient shown by every element, if one.
};

/**
 * Classify the paint that \p target shows.
 *
 * Classification reads computed style, so an element that inherits a gradient from its group
 * shows that gradient. An `!important` stylesheet declaration of the property, a `<use>` whose
 * definition declares the property, an external reference, a non-gradient paint server, or a
 * gradient whose users are unknown makes the element, and so the target, read-only. When the index
 * is incomplete, solid and none paints still classify as such, while gradients and references to
 * elements the index cannot find are read-only with \ref PaintReadOnlyReason::UsersUnknown; a
 * gradient read-only for that reason is still reported in \ref ElementPaint::gradient.
 *
 * @param index Usage index for the target's document.
 * @param target Edit target.
 */
[[nodiscard]] TargetPaint ClassifyTargetPaint(const PaintServerUsageIndex& index,
                                              const PaintEditTarget& target);

}  // namespace donner::editor
