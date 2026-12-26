#pragma once
/// @file

#include <algorithm>
#include <bitset>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <vector>

#include "donner/base/EcsRegistry.h"
#include "donner/base/FileOffset.h"
#include "donner/base/ParseWarningSink.h"
#include "donner/base/VectorSet.h"
#include "donner/css/Color.h"
#include "donner/css/Declaration.h"
#include "donner/css/Specificity.h"
#include "donner/css/selectors/ComplexSelector.h"
#include "donner/css/selectors/SelectorMatchOptions.h"
#include "donner/svg/components/DocumentResourceFamilyBudget.h"
#include "donner/svg/components/style/ComputedStyleComponent.h"
#include "donner/svg/components/style/ExternalUseStyleContext.h"
#include "donner/svg/components/style/StyleCascadeMetrics.h"
#include "donner/svg/components/style/StylePassScheduler.h"

namespace donner::css {
struct SelectorRule;
}  // namespace donner::css

namespace donner::svg::components {

class RuleIndex;

/// Optional pass-local ancestor test. The owning pass keeps the document stable while it runs.
class CascadeAncestorFilter {
public:
  virtual ~CascadeAncestorFilter() = default;
  /// Return true only when an ancestor predicate proves this candidate cannot match.
  virtual bool rejects(Entity treeEntity, const RuleIndex& index, std::uint32_t position) = 0;
};

/// A document may install a provider to create an independent filter for each executing context.
/// An absent provider, or a null result, selects ordinary matching. Creation must be safe across
/// independent document preparations. Each filter runs on its bound thread and can be destroyed
/// on the pass owner after the join.
struct CascadeAncestorFilters {
  /// Conservative size of one filter's object and retained scratch. Charged before construction.
  std::size_t maximumBytesPerWorker = 0;
  std::function<std::unique_ptr<CascadeAncestorFilter>(const Registry&, StyleCascadeCounters&)>
      create;
};

class AnimationContextualWorkBudget;
class AnimationResourceBudget;
class MatchedPropertiesCache;
struct MatchedPropertiesKey;
class DocumentLayerOrder;
class StyleAncestorFilter;
struct StyleComponent;

/**
 * Test-only switch: while a registry's context holds this, the cascade and
 * \ref StyleSystem::collectMatchedStyleRules test every rule of every applicable stylesheet
 * against every element instead of only the rule index's candidates. Differential tests compare
 * the two; nothing else changes, so any difference is a rule the index wrongly skipped.
 */
struct UnindexedCascadeForTesting {};

/// Runs the ordinary cascade without its ancestor filter for differential comparisons.
struct UnfilteredCascadeForTesting {};

/// Optional User-Agent `:root { color: ... }` value for host-driven subdocuments such as OpenType
/// SVG glyphs, allowing host `currentColor` changes without reparsing User-Agent stylesheet text.
struct UserAgentRootColorContext {
  css::RGBA color = css::RGBA(0, 0, 0, 255);  //!< User-Agent `:root` `color` fallback.
};

/// Test-only rule-to-element allowance for the old-and-new stylesheet edit scan.
struct StylesheetEditScanLimitsForTesting {
  std::size_t ruleElementMatches;  //!< Maximum selector-rule and element pairs to inspect.
};

/** Aggregate stylesheet cascade and selector traversal budget for one style-computation pass. */
class StyleResourceBudget {
public:
  /// Default maximum rule-to-element matches in one computation pass.
  static constexpr std::size_t kMaximumRuleElementMatches = 1024 * 1024;
  /// Default maximum declaration applications in one pass.
  static constexpr std::size_t kMaximumDeclarationApplications = 1024 * 1024;
  /// Default maximum aggregate declaration component work units.
  static constexpr std::size_t kMaximumDeclarationComponentWork = 16 * 1024 * 1024;
  /// Default maximum aggregate declaration source bytes charged.
  static constexpr std::size_t kMaximumDeclarationByteWork = 16 * 1024 * 1024;
  /// Default maximum retained complex-property bytes.
  static constexpr std::size_t kMaximumComplexPropertyBytes = 64 * 1024 * 1024;
  /// Default maximum path bytes external-use measurement retains in one frame.
  static constexpr std::size_t kMaximumExternalMeasureGeometryBytes = 32 * 1024 * 1024;

  /// Independent cascade, traversal, and retained-property limits.
  struct Limits {
    /// Maximum rule-to-element matches.
    std::size_t ruleElementMatches = kMaximumRuleElementMatches;
    /// Maximum declaration applications.
    std::size_t declarationApplications = kMaximumDeclarationApplications;
    /// Maximum aggregate declaration component work units.
    std::size_t declarationComponentWork = kMaximumDeclarationComponentWork;
    /// Maximum aggregate declaration source bytes charged.
    std::size_t declarationByteWork = kMaximumDeclarationByteWork;
    /// Maximum retained complex-property bytes for this budget.
    std::size_t complexPropertyBytes = kMaximumComplexPropertyBytes;
    /// Maximum selector traversal steps.
    std::size_t selectorTraversalSteps = css::SelectorTraversalBudget::kMaximumSteps;
    /// Maximum entities laid out per frame to measure external-use content for host effects.
    std::size_t externalMeasureEntities = kMaximumRuleElementMatches;
    /// Maximum path bytes retained per frame by external-use content measured for host effects.
    std::size_t externalMeasureGeometryBytes = kMaximumExternalMeasureGeometryBytes;

    /// Compare every work and retained-resource ceiling.
    bool operator==(const Limits&) const = default;
  };

  /**
   * Construct a style budget with default limits.
   * @param family Optional shared document-family envelope for retained style bytes.
   */
  explicit StyleResourceBudget(std::shared_ptr<DocumentResourceFamilyBudget> family = nullptr)
      : retainedStyleBytes_(std::make_shared<RetainedStyleBytes>(kMaximumComplexPropertyBytes,
                                                                 std::move(family))) {}
  /**
   * Construct a style budget with caller-supplied limits.
   * @param limits Cascade, traversal, and retained-property ceilings.
   * @param family Optional shared document-family envelope for retained style bytes.
   */
  explicit StyleResourceBudget(Limits limits,
                               std::shared_ptr<DocumentResourceFamilyBudget> family = nullptr)
      : limits_(limits),
        selectorTraversal_(limits.selectorTraversalSteps),
        retainedStyleBytes_(
            std::make_shared<RetainedStyleBytes>(limits.complexPropertyBytes, std::move(family))) {}

  /**
   * Give a worker independent work counters while charging records to the document.
   * @param document Budget that owns the retained-byte account.
   * @param share Work limits assigned before dispatch. The document supplies the retained-byte
   * limit.
   */
  StyleResourceBudget(const StyleResourceBudget& document, Limits share)
      : externalMeasureGeometryExhausted_(document.externalMeasureGeometryExhausted_),
        externalResourceWarning_(document.externalResourceWarning_),
        variableLimitWarning_(document.variableLimitWarning_),
        limits_(document.remainingWorkLimits(share)),
        selectorTraversal_(document.selectorTraversal().share(limits_.selectorTraversalSteps)),
        rejected_(document.rejected()),
        retainedStyleBytes_(document.retainedStyleBytes_) {}

  /// Clamp a requested share to work still available locally and in the aggregate envelope.
  [[nodiscard]] Limits remainingWorkLimits(Limits requested) const {
    if (aggregateWork_) {
      requested = aggregateWork_->remainingWorkLimits(requested);
    }
    requested.ruleElementMatches =
        std::min({requested.ruleElementMatches, limits_.ruleElementMatches - ruleElementMatches_,
                  limits_.ruleElementMatches - externalInstanceWork_});
    requested.declarationApplications =
        std::min(requested.declarationApplications,
                 limits_.declarationApplications - declarationApplications_);
    requested.declarationComponentWork =
        std::min(requested.declarationComponentWork,
                 limits_.declarationComponentWork - declarationComponentWork_);
    requested.declarationByteWork =
        std::min(requested.declarationByteWork, limits_.declarationByteWork - declarationByteWork_);
    requested.selectorTraversalSteps =
        std::min(requested.selectorTraversalSteps,
                 selectorTraversal().maximumSteps() - selectorTraversal().steps());
    requested.externalMeasureEntities = std::min(
        requested.externalMeasureEntities, limits_.externalMeasureEntities - externalMeasureWork_);
    requested.externalMeasureGeometryBytes =
        std::min(requested.externalMeasureGeometryBytes,
                 limits_.externalMeasureGeometryBytes - externalMeasureGeometryBytes_);
    requested.complexPropertyBytes = limits_.complexPropertyBytes;
    return requested;
  }

  StyleResourceBudget(const StyleResourceBudget&) = delete;
  StyleResourceBudget& operator=(const StyleResourceBudget&) = delete;
  /**
   * Transfer counters and retained-property reservations from another budget.
   * Only move a budget when no OwnerScope or ActiveRegistryScope refers to it.
   * @param other Budget whose family charge moves to this instance.
   */
  StyleResourceBudget(StyleResourceBudget&& other) noexcept
      : contextualAnimationWork_(std::move(other.contextualAnimationWork_)),
        externalInstanceWork_(other.externalInstanceWork_),
        externalMeasureWork_(other.externalMeasureWork_),
        externalMeasureGeometryBytes_(other.externalMeasureGeometryBytes_),
        externalMeasureGeometryComparisons_(other.externalMeasureGeometryComparisons_),
        externalMeasureGeometryExhausted_(other.externalMeasureGeometryExhausted_),
        externalResourceWarning_(other.externalResourceWarning_),
        variableLimitWarning_(other.variableLimitWarning_),
        aggregateWork_(other.aggregateWork_),
        limits_(other.limits_),
        selectorTraversal_(std::move(other.selectorTraversal_)),
        ruleElementMatches_(other.ruleElementMatches_),
        declarationApplications_(other.declarationApplications_),
        declarationComponentWork_(other.declarationComponentWork_),
        declarationByteWork_(other.declarationByteWork_),
        rejected_(other.rejected_),
        retainedStyleBytes_(std::move(other.retainedStyleBytes_)) {
    other.aggregateWork_ = nullptr;
    other.externalInstanceWork_ = 0;
    other.externalMeasureWork_ = 0;
    other.externalMeasureGeometryBytes_ = 0;
    other.externalMeasureGeometryComparisons_ = 0;
    other.externalMeasureGeometryExhausted_ = false;
  }
  StyleResourceBudget& operator=(StyleResourceBudget&&) = delete;

  /** Shared owner scope; nested recording and fallback work preserves the current allowance. */
  class OwnerScope {
  public:
    /**
     * Begin one logical render operation, resetting only its outermost scope.
     * @param budget Shared allowance for serialized owner-frame traversal.
     */
    explicit OwnerScope(StyleResourceBudget& budget)
        : budget_(budget), previous_(std::exchange(budget.ownerActive_, true)) {
      if (!previous_) {
        budget_.reset();
        budget_.resetContextualAnimationWork();
      }
    }
    ~OwnerScope() { budget_.ownerActive_ = previous_; }
    OwnerScope(const OwnerScope&) = delete;
    OwnerScope& operator=(const OwnerScope&) = delete;

  private:
    StyleResourceBudget& budget_;
    bool previous_;
  };

  /** Keep mutable document storage active throughout preparation, drawing and restoration. */
  class ActiveRegistryScope {
  public:
    /**
     * Mark a registry active without removing an enclosing scope's registration.
     * @param budget Shared traversal identity context.
     * @param registry Mutable storage protected by the caller's document access.
     */
    ActiveRegistryScope(StyleResourceBudget& budget, Registry& registry);
    ~ActiveRegistryScope();
    ActiveRegistryScope(const ActiveRegistryScope&) = delete;
    ActiveRegistryScope& operator=(const ActiveRegistryScope&) = delete;

  private:
    StyleResourceBudget& budget_;
    Registry* registry_;
    bool inserted_;
    bool hadContext_ = false;
    std::shared_ptr<AnimationContextualWorkBudget> boundContextualWork_;
    std::shared_ptr<AnimationContextualWorkBudget> previousContext_;
    std::shared_ptr<AnimationContextualWorkBudget> previousBudget_;
  };

  /**
   * Return whether mutable storage is already on this render operation's traversal stack.
   * @param registry Storage considered for child admission.
   */
  bool isRegistryActive(const Registry& registry) const {
    return activeRegistries_.contains(&registry);
  }

  /// Admit bounded entity work for one external-use preparation against the frame allowance.
  bool reserveExternalInstanceWork(std::size_t entities) {
    if (rejected_ || entities > limits_.ruleElementMatches - externalInstanceWork_) {
      rejected_ = true;
      return false;
    }
    externalInstanceWork_ += entities;
    return true;
  }

  /// External-use instance work admitted in the current frame.
  [[nodiscard]] std::size_t externalInstanceWork() const { return externalInstanceWork_; }

  /**
   * Admit bounded entity work for laying out one external-use occurrence to measure its bounds
   * for a host effect, against a frame allowance of its own. Measuring recurses into the
   * occurrence's own external uses, so without an allowance a family of documents that each use
   * the next several times would cost exponential work. A refusal leaves drawing unaffected.
   * @param entities Entities the measured occurrence lays out.
   * @return True when the work fits the remaining measurement allowance.
   */
  bool reserveExternalMeasureWork(std::size_t entities) {
    if (entities > limits_.externalMeasureEntities - externalMeasureWork_) {
      return false;
    }
    externalMeasureWork_ += entities;
    return true;
  }

  /// External-use measurement work admitted in the current frame.
  [[nodiscard]] std::size_t externalMeasureWork() const { return externalMeasureWork_; }

  /**
   * Admit @p bytes of path geometry that external-use measurement retains until the frame ends,
   * against a frame allowance of its own. The first refusal exhausts the allowance for the frame.
   * @param bytes Bytes of one retained path copy.
   * @return True when the bytes fit the remaining allowance.
   */
  bool reserveExternalMeasureGeometryBytes(std::size_t bytes) {
    if (externalMeasureGeometryExhausted_ ||
        bytes > limits_.externalMeasureGeometryBytes - externalMeasureGeometryBytes_) {
      externalMeasureGeometryExhausted_ = true;
      return false;
    }
    externalMeasureGeometryBytes_ += bytes;
    return true;
  }

  /// Path bytes external-use measurement retains in the current frame.
  [[nodiscard]] std::size_t externalMeasureGeometryBytes() const {
    return externalMeasureGeometryBytes_;
  }

  /// Whether a path copy external-use measurement asked to retain did not fit the current frame's
  /// allowance, after which no more are retained.
  [[nodiscard]] bool externalMeasureGeometryExhausted() const {
    return externalMeasureGeometryExhausted_;
  }

  /// Count one full comparison of a measured path against a retained path copy.
  void noteExternalMeasureGeometryComparison() { ++externalMeasureGeometryComparisons_; }

  /// Full path comparisons external-use measurement made in the current frame.
  [[nodiscard]] std::size_t externalMeasureGeometryComparisons() const {
    return externalMeasureGeometryComparisons_;
  }

  /// Return true once per frame when an unsupported inherited resource needs a diagnostic.
  bool reportExternalResourceWarning() { return !std::exchange(externalResourceWarning_, true); }

  /// Return true for the first variable expansion refusal of the pass.
  bool reportVariableLimitWarning() {
    return aggregateWork_ ? aggregateWork_->reportVariableLimitWarning()
                          : !std::exchange(variableLimitWarning_, true);
  }

  /// Set a frame-wide aggregate work allowance while an external-use scope is active.
  void setAggregateWorkBudget(StyleResourceBudget* budget) { aggregateWork_ = budget; }

  /// Reset traversal, match/declaration counters and local refusal; retained bytes remain.
  void reset() {
    selectorTraversal_.reset();
    ruleElementMatches_ = 0;
    declarationApplications_ = 0;
    declarationComponentWork_ = 0;
    declarationByteWork_ = 0;
    rejected_ = false;
    externalInstanceWork_ = 0;
    externalMeasureWork_ = 0;
    externalMeasureGeometryBytes_ = 0;
    externalMeasureGeometryComparisons_ = 0;
    externalMeasureGeometryExhausted_ = false;
    externalResourceWarning_ = false;
    variableLimitWarning_ = false;
  }

  /// Charge one rule-to-element match, or latch rejection when a limit has been reached.
  [[nodiscard]] bool reserveRuleElementMatch() {
    if (rejected_ || selectorTraversal_.rejected() ||
        ruleElementMatches_ >= limits_.ruleElementMatches) {
      rejected_ = true;
      return false;
    }
    if (aggregateWork_ && !aggregateWork_->reserveRuleElementMatch()) {
      rejected_ = true;
      return false;
    }
    ++ruleElementMatches_;
    return true;
  }

  /**
   * Charge one declaration application and its associated component and source work.
   * @param componentCount Component work units for this application.
   * @param sourceBytes Source bytes charged for this application.
   * @return True when all charges fit; false after a prior or current refusal.
   */
  [[nodiscard]] bool reserveDeclarationApplication(std::size_t componentCount = 0,
                                                   std::size_t sourceBytes = 0) {
    if (rejected_ || selectorTraversal_.rejected() ||
        declarationApplications_ >= limits_.declarationApplications ||
        declarationComponentWork_ > limits_.declarationComponentWork ||
        componentCount > limits_.declarationComponentWork - declarationComponentWork_ ||
        declarationByteWork_ > limits_.declarationByteWork ||
        sourceBytes > limits_.declarationByteWork - declarationByteWork_) {
      rejected_ = true;
      return false;
    }
    if (aggregateWork_ &&
        !aggregateWork_->reserveDeclarationApplication(componentCount, sourceBytes)) {
      rejected_ = true;
      return false;
    }
    ++declarationApplications_;
    declarationComponentWork_ += componentCount;
    declarationByteWork_ += sourceBytes;
    return true;
  }

  /** Test a declaration-work sequence without changing counters or refusal state. */
  [[nodiscard]] bool canReserveDeclarationWork(std::size_t applications, std::size_t componentCount,
                                               std::size_t sourceBytes) const {
    if (rejected_ || selectorTraversal_.rejected() ||
        declarationApplications_ > limits_.declarationApplications ||
        declarationComponentWork_ > limits_.declarationComponentWork ||
        declarationByteWork_ > limits_.declarationByteWork ||
        applications > limits_.declarationApplications - declarationApplications_ ||
        componentCount > limits_.declarationComponentWork - declarationComponentWork_ ||
        sourceBytes > limits_.declarationByteWork - declarationByteWork_) {
      return false;
    }
    return !aggregateWork_ ||
           aggregateWork_->canReserveDeclarationWork(applications, componentCount, sourceBytes);
  }

  /// Charge output generated by one substitution without charging another application.
  [[nodiscard]] bool reserveGeneratedDeclarationWork(std::size_t components, std::size_t bytes) {
    if (!canReserveDeclarationWork(0, components, bytes) ||
        (aggregateWork_ && !aggregateWork_->reserveGeneratedDeclarationWork(components, bytes))) {
      return false;
    }
    declarationComponentWork_ += components;
    declarationByteWork_ += bytes;
    return true;
  }

  /// Admit previously measured selector work if it fits; declining leaves all counters unchanged.
  [[nodiscard]] bool tryReplaySelectorWork(std::size_t rules, std::size_t steps) {
    if (aggregateWork_ || rejected_ || rules > limits_.ruleElementMatches - ruleElementMatches_ ||
        !selectorTraversal_.tryConsumeMeasured(steps)) {
      return false;
    }
    ruleElementMatches_ += rules;
    return true;
  }

  /// Debit a complete cache-hit sequence. A declined shortcut leaves ordinary serial admission
  /// intact.
  bool tryReplayCacheHit(std::size_t rules, std::size_t applications, std::size_t components,
                         std::size_t bytes, std::size_t traversal) {
    if (!canReserveDeclarationWork(applications, components, bytes) ||
        !tryReplaySelectorWork(rules, traversal)) {
      return false;
    }
    declarationApplications_ += applications;
    declarationComponentWork_ += components;
    declarationByteWork_ += bytes;
    return true;
  }

  /** Charge one immutable computed-style record for exactly its lifetime. */
  [[nodiscard]] bool retainComputedStyle(ComputedStyle& style, std::size_t byteCount) {
    if (style.retainedStyleBytes_) {
      return false;
    }
    if (byteCount != 0 && rejected_) {
      return false;
    }
    if (!style.retainBytes(retainedStyleBytes_, byteCount)) {
      rejected_ = true;
      return false;
    }
    return true;
  }

  /// Stop admitting style work after canonical custom-property storage was refused.
  void noteRetainedCustomPropertyRefusal() { rejected_ = true; }

  /// Return whether bytes fit without changing counters or refusal state.
  [[nodiscard]] bool canRetainComputedStyle(std::size_t byteCount) const {
    return byteCount == 0 || (!rejected_ && retainedStyleBytes_->canReserve(byteCount));
  }

  /// Shared account held by every computed-style record created for this document.
  [[nodiscard]] const std::shared_ptr<RetainedStyleBytes>& retainedStyleBytes() const {
    return retainedStyleBytes_;
  }

  /// Return the mutable selector traversal budget for this computation pass.
  [[nodiscard]] css::SelectorTraversalBudget& selectorTraversal() {
    return aggregateWork_ ? aggregateWork_->selectorTraversal() : selectorTraversal_;
  }
  /// Return the selector traversal budget for this computation pass.
  [[nodiscard]] const css::SelectorTraversalBudget& selectorTraversal() const {
    return aggregateWork_ ? aggregateWork_->selectorTraversal() : selectorTraversal_;
  }
  /// Return the number of rule-to-element matches charged.
  [[nodiscard]] std::size_t ruleElementMatches() const { return ruleElementMatches_; }
  /// Return the number of declaration applications charged.
  [[nodiscard]] std::size_t declarationApplications() const { return declarationApplications_; }
  /// Return aggregate declaration component work units charged.
  [[nodiscard]] std::size_t declarationComponentWork() const { return declarationComponentWork_; }
  /// Return aggregate declaration source bytes charged.
  [[nodiscard]] std::size_t declarationByteWork() const { return declarationByteWork_; }
  /// Return retained complex-property bytes charged to this budget.
  [[nodiscard]] std::size_t complexPropertyBytes() const {
    return retainedStyleBytes_->retainedBytes();
  }
  /// Return whether this budget or its selector traversal budget refused work.
  [[nodiscard]] bool rejected() const {
    return rejected_ || selectorTraversal_.rejected() ||
           (aggregateWork_ && aggregateWork_->rejected());
  }
  /// Return the active cascade, traversal, and retained-property ceilings.
  [[nodiscard]] const Limits& limits() const { return limits_; }

private:
  std::shared_ptr<AnimationContextualWorkBudget> contextualAnimationWorkBudget();
  void resetContextualAnimationWork();

  bool ownerActive_ = false;
  VectorSet<const Registry*> activeRegistries_;
  std::shared_ptr<AnimationContextualWorkBudget> contextualAnimationWork_;
  std::size_t externalInstanceWork_ = 0;
  std::size_t externalMeasureWork_ = 0;
  std::size_t externalMeasureGeometryBytes_ = 0;
  std::size_t externalMeasureGeometryComparisons_ = 0;
  bool externalMeasureGeometryExhausted_ = false;
  bool externalResourceWarning_ = false;
  bool variableLimitWarning_ = false;
  StyleResourceBudget* aggregateWork_ = nullptr;
  Limits limits_;
  css::SelectorTraversalBudget selectorTraversal_;
  std::size_t ruleElementMatches_ = 0;
  std::size_t declarationApplications_ = 0;
  std::size_t declarationComponentWork_ = 0;
  std::size_t declarationByteWork_ = 0;
  bool rejected_ = false;
  std::shared_ptr<RetainedStyleBytes> retainedStyleBytes_;
};

/// Diagnostic record for one stylesheet rule that matched an element.
struct MatchedStyleRule {
  Entity stylesheetEntity = entt::null;  ///< Entity carrying the matched stylesheet.
  std::size_t ruleIndex = 0;             ///< Index of the matched rule within the stylesheet.
  std::size_t selectorEntryIndex = 0;    ///< Index of the matched selector-list entry.
  css::Specificity specificity;          ///< Specificity used for cascading this rule.
  bool isUserAgentStylesheet = false;    ///< True when this came from the built-in UA stylesheet.
  std::optional<SourceRange> ruleCssRange;           ///< Rule range in the parsed CSS text.
  std::optional<SourceRange> selectorCssRange;       ///< Selector range in the parsed CSS text.
  std::optional<SourceRange> ruleSourceRange;        ///< Matched rule range in SVG source.
  std::optional<SourceRange> selectorSourceRange;    ///< Matched selector branch in SVG source.
  std::vector<SourceRange> declarationSourceRanges;  ///< Declaration ranges in SVG source.

  /// Equality operator.
  bool operator==(const MatchedStyleRule& other) const = default;
};

/// Parsed cascade input for one selector branch that matched an element.
struct MatchedStyleSelector {
  Entity stylesheetEntity = entt::null;        ///< Owning component, or null for an import.
  css::ComplexSelector selector;               ///< Exact selector-list branch that matched.
  css::Specificity specificity;                ///< Specificity used for cascading this rule.
  bool isUserAgentStylesheet = false;          ///< Whether this is a built-in UA rule.
  std::vector<css::Declaration> declarations;  ///< Parsed declarations in authored order.
};

/// Remaining declaration projection work shared across parsed selector queries.
struct MatchedStyleDeclarationBudget {
  std::size_t count;
  std::size_t bytes;
};

/// Bounded result of collecting parsed selector matches across the complete cascade.
struct MatchedStyleSelectorResult {
  std::vector<MatchedStyleSelector> selectors;  ///< Matches in cascade scan order.
  bool rejected = false;  ///< True when an output or imported-sheet limit stopped the query.
};

/// Stylesheet rule found at a document source offset.
struct StyleRuleAtSourceOffset {
  Entity stylesheetEntity = entt::null;           ///< Entity carrying the stylesheet.
  std::size_t ruleIndex = 0;                      ///< Index of the source rule.
  std::optional<std::size_t> selectorEntryIndex;  ///< Selector-list entry containing the offset.
  SourceRange ruleSourceRange{FileOffset::Offset(0),
                              FileOffset::Offset(0)};  ///< Rule range in SVG source.
  SourceRange selectorSourceRange{FileOffset::Offset(0),
                                  FileOffset::Offset(0)};  ///< Selector range in SVG source.

  /// Equality operator.
  bool operator==(const StyleRuleAtSourceOffset& other) const = default;
};

/// Internal result of one aggregate custom-property provenance query.
struct CustomPropertyDeclarationBatchResult {
  std::vector<std::optional<SourceRange>> declarations;
  std::size_t work = 0;
  bool budgetExceeded = false;
  bool complete = false;
};

/**
 * Computes stylesheet information for elements, applying the CSS cascade and inheritance rules.
 *
 * @ingroup ecs_systems
 * @see https://www.w3.org/TR/SVG2/shapes.html
 */
class StyleSystem {
public:
  /// Candidate rule positions the per-thread list used by the cascade keeps between elements, in
  /// entries: an element's cascade that needed more releases the list afterwards, so a large
  /// stylesheet does not pin its memory for the life of the thread. Equal to the stylesheet
  /// parser's rule limit, the most candidates one sheet has once duplicates are removed.
  static constexpr std::size_t kRetainedCandidateCapacity = 4096;

  /// Capacity of the calling thread's candidate list, in entries, for tests of the retention cap.
  static std::size_t CandidateListCapacityForTesting();

  /// Resolve definite automatic root dimensions without mutating style or layout state.
  static std::optional<Vector2d> resolveAutomaticViewportSize(const Registry& registry);

  /**
   * Whether \p declaration of the property \p name applies to the geometry of \p entity.
   *
   * XML attributes and properties other than `x`, `y`, `width`, and `height` always apply. CSS
   * declarations of those four all apply to the outermost `<svg>`, `<image>`, `<foreignObject>`,
   * `<rect>`, and `<pattern>`; only `x` and `y` apply to nested `<svg>` and `<use>`; and none apply
   * to `<symbol>` and other element types.
   *
   * SVG 2 section 7.8 says that CSS `width` and `height` are ignored on nested `<svg>`, `<use>`,
   * and `<symbol>`. The specification is ambiguous for `x` and `y` on `<symbol>`: section 5.4 gives
   * them the same effect as on `<svg>`, but the "Applies to" lists in sections 7.6 and 7.7 omit
   * `<symbol>`. Donner follows Chromium, which ignores the CSS declarations and honors the XML
   * attributes. The same lists omit `<use>`, where section 5.5 and Chromium both apply CSS `x` and
   * `y`.
   *
   * @param registry Registry that owns the entity.
   * @param entity Light or shadow entity.
   * @param name Property name.
   * @param declaration Declaration that won the cascade for \p name.
   * @return True if the declaration applies to \p entity.
   */
  static bool acceptsSizedElementDeclaration(const Registry& registry, Entity entity,
                                             std::string_view name,
                                             const parser::UnparsedProperty& declaration);

  /// Replay viewport-dependent font sizes against an owner-measured automatic viewport.
  static bool recomputeViewportFontSizes(Registry& registry, Vector2d viewport,
                                         ParseWarningSink& warningSink);

  /**
   * Compute the style for the given entity handle, applying the CSS cascade and inheritance rules.
   *
   * @param handle Entity handle to compute the style for
   * @param warningSink Containing any warnings found
   * @returns Computed style component for the entity
   */
  const ComputedStyleComponent& computeStyle(EntityHandle handle, ParseWarningSink& warningSink);

  class PreparationLease;

  /**
   * Exclusive provisional storage for one executing cascade context. A full front or an
   * unbounded payload declines speculation, leaving admission to the serial document owner.
   */
  class StagedRecords {
  public:
    /// Maximum fixed record storage plus owned dynamic payload retained by this context.
    static constexpr std::size_t kMaximumBytes = 1024 * 1024;
    /// Maximum provisional records, including those evicted from the worker cache.
    static constexpr std::size_t kMaximumRecords = 128;

    StagedRecords() = default;
    /// Keep the worker reservation attached to any surviving provisional reference.
    explicit StagedRecords(std::shared_ptr<const PreparationLease> lease,
                           std::uint32_t firstRecord = 0)
        : lease_(std::move(lease)), firstRecord_(firstRecord) {}
    StagedRecords(const StagedRecords&) = delete;
    StagedRecords& operator=(const StagedRecords&) = delete;

    /// Whether a candidate required a serial replay.
    bool declined() const { return declined_; }
    /// Fixed record storage and dynamic payload held until the pass's last reference.
    std::size_t retainedBytes() const;

  private:
    friend class StyleSystem;
    struct Storage;
    std::shared_ptr<const ComputedStyle> retain(ComputedStyle& record);
    std::shared_ptr<const PreparationLease> lease_;
    std::shared_ptr<Storage> storage_;
    std::uint32_t firstRecord_ = 0;
    bool declined_ = false;
  };

  /// Mutable state used exclusively by one worker or by a nested serial cascade.
  struct CascadePass {
    StyleResourceBudget& budget;     ///< Work allowance and shared record account.
    StyleCascadeCounters& counters;  ///< Work attributed to this pass.
    MatchedPropertiesCache&
        cache;  ///< Cache exclusive to this worker and this stylesheet generation.
    unsigned activeCascades = 0;                    ///< Nesting for whole-registry copy accounting.
    StagedRecords* staging = nullptr;               ///< Optional worker-private tentative output.
    StyleAncestorFilter* ancestorFilter = nullptr;  ///< Optional pass-owned ancestor filter.
    const DocumentLayerOrder* layers = nullptr;     ///< Frozen document layer ranks, if used.
    CascadeAncestorFilter* testFilter = nullptr;    ///< Optional test provider owned by the pass.
  };

  /**
   * Cascade a static element after its parent and the document root have been published.
   * The caller holds document access, initializes the component types before dispatch, and
   * keeps the pools stable until the join. The cache belongs to this document and stylesheet
   * generation. Animated documents and external occurrences use the serial cascade.
   * @param registry Read-only document storage.
   * @param entity Element whose slot the caller owns exclusively.
   * @param output Previously emplaced computed-style slot for the element.
   * @param pass Mutable work and cache state exclusive to this worker.
   * @param warnings Worker-owned diagnostic sink.
   */
  static void computePreparedStyle(const Registry& registry, Entity entity,
                                   ComputedStyleComponent& output, CascadePass& pass,
                                   ParseWarningSink& warnings);

  /**
   * Holds bounded selector traces for a static document while the caller owns its access.
   * Input slots must already exist and be empty, and each input entity occurs once.
   * After workers join, commit visits the original requests through the serial cache and budget.
   */
  class PreparedBatch {
  public:
    /// Above this bound the caller uses the existing serial path without allocating traces.
    static constexpr std::size_t kMaximumElements = 32768;
    /// Per-context bytes reserved against the separate document and family preparation limits.
    static std::size_t workerReservationBytes();

    /// @param registry Document under exclusive access until commit.
    /// @param entities All new slots, including missing ancestors of selective requests.
    /// @param contexts Maximum executing contexts, including caller fallback.
    /// @param collectWarnings Whether the caller collects diagnostics.
    /// @param preparedIndex Optional immutable forest index whose packed span is \p entities.
    PreparedBatch(Registry& registry, std::span<const Entity> entities, std::size_t contexts,
                  bool collectWarnings = true, bool enableFilter = false,
                  const entt::sparse_set* preparedIndex = nullptr);

    class Worker;
    /// Bind a context to the executing thread. A new context over the bound requests serial replay.
    Worker* bindWorker();
    /// Publish a missing document root and its ancestor chain before admitting concurrent tasks.
    bool prepareDocumentRoot();
    ~PreparedBatch();
    PreparedBatch(const PreparedBatch&) = delete;
    PreparedBatch& operator=(const PreparedBatch&) = delete;

    /// Compute one slot after its parent's publication, using a private worker pass.
    /// @param entity Entity exclusively assigned to this task.
    /// @param worker Context returned by this batch on the executing thread.
    /// @return True if the element produced a usable provisional result.
    bool compute(Entity entity, Worker& worker);
    /// Process an input by its position in the immutable entity span.
    /// A caller may defer publication on a leaf that no other worker will read.
    bool computeAt(std::size_t index, Entity entity, Worker& worker, bool publishSlot = true);

    /// Discard provisional records, then replay requests with ordinary serial admission and
    /// diagnostics.
    /// @param requests Original serial storage order for this pass.
    /// @param warnings Canonical document warning sink.
    /// @param useTraces False after speculative resource pressure or incomplete execution.
    /// @return Number of elements whose recorded selector work the owner accepted.
    std::size_t commit(std::span<const Entity> requests, ParseWarningSink& warnings,
                       bool useTraces);

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
  };

  /// What \ref computeAllStyles does with existing computed styles when the whole document needs
  /// restyling (\ref RenderTreeState::needsFullStyleRecompute on a built document).
  enum class FullRestyle {
    /// Discard every computed style, then compute the whole document.
    DiscardAndRecompute,
    /// Compute only entities without a computed style. For a caller that already discarded the
    /// stale styles with \ref discardComputedStylesForFullRestyle and runs several passes over one
    /// rebuild, so each entity is cascaded once.
    ComputeMissing,
  };

  /**
   * Compute `::first-line` and `::first-letter` pseudo-element styles for one `<text>` entity.
   *
   * @param registry Registry containing stylesheets and element styles.
   * @param entity `<text>` entity to inspect.
   * @param warningSink Containing any warnings found.
   */
  void computeTextPseudoStylesForEntity(Registry& registry, Entity entity,
                                        ParseWarningSink& warningSink) const;

  /// Metadata produced alongside \ref resolveOccurrencePseudoStyle.
  struct OccurrencePseudoMetadata {
    std::optional<double> pseudoOpacity;  ///< Combined `::first-line` / `::first-letter` opacity.
    bool overridesFill = false;           ///< True if a pseudo layer overrode `fill`.
    bool overridesStroke = false;         ///< True if a pseudo layer overrode `stroke`.
  };

  /**
   * Re-resolves `::first-line` and/or `::first-letter` pseudo-element overrides against a `<use>`
   * occurrence's style so relative font sizes, font-relative lengths, and `inherit` values evaluate
   * in the occurrence's inheritance context rather than the light tree.
   *
   * @param registry Registry containing the text root's pseudo-element declarations.
   * @param textRootEntity Originating `<text>` entity in the light tree.
   * @param spanSourceEntity Originating `<text>` or `<tspan>` entity in the light tree.
   * @param styleEntity Occurrence style entity (shadow `<text>` / `<tspan>`).
   * @param occurrenceStyle Resolved style properties of \p styleEntity.
   * @param hasFirstLine True when the span carries `::first-line` styling.
   * @param hasFirstLetter True when the span carries `::first-letter` styling.
   * @param firstLineMask Properties overridden by `::first-line` on this span.
   * @param firstLetterMask Properties overridden by `::first-letter` on this span.
   * @param outMeta Optional output for occurrence-resolved opacity and paint override flags.
   * @return Merged PropertyRegistry with pseudo overrides resolved against \p occurrenceStyle.
   */
  static PropertyRegistry resolveOccurrencePseudoStyle(
      Registry& registry, Entity textRootEntity, Entity spanSourceEntity, Entity styleEntity,
      const PropertyRegistry& occurrenceStyle, bool hasFirstLine, bool hasFirstLetter,
      const std::bitset<PropertyRegistry::numProperties()>& firstLineMask,
      const std::bitset<PropertyRegistry::numProperties()>& firstLetterMask,
      OccurrencePseudoMetadata* outMeta = nullptr);

  /**
   * Computes the style for all entities in the registry.
   *
   * @param registry Registry to compute the styles, used to query for all entities in the tree.
   * @param warningSink Containing any warnings found
   * @param fullRestyle What a whole-document restyle does with existing computed styles.
   * @param scheduler Optional scheduler borrowed for this invocation.
   */
  void computeAllStyles(Registry& registry, ParseWarningSink& warningSink,
                        FullRestyle fullRestyle = FullRestyle::DiscardAndRecompute,
                        StylePassScheduler scheduler = {});

  /**
   * Computes the style for the given entities in the registry.
   *
   * @param registry Registry containing the entities
   * @param entities Entities to compute
   * @param warningSink Containing any warnings found
   */
  void computeStylesFor(Registry& registry, std::span<const Entity> entities,
                        ParseWarningSink& warningSink);

  /**
   * Update the style attribute on an element, merging new declarations with existing ones.
   *
   * Declarations in \p style override existing declarations with the same property name.
   * The merged result is written back to the `style` attribute and the PropertyRegistry is updated.
   *
   * @param handle Entity handle to update.
   * @param style CSS style string to merge, e.g. "fill: red; opacity: 0.5".
   * @param invalidateCachedStyle False when the caller needs the old style for edit routing.
   * @return Whether a style was successfully merged.
   */
  bool updateStyle(EntityHandle handle, std::string_view style, bool invalidateCachedStyle = true);

  /**
   * Collect stylesheet rules that match \p handle using the same selector matching and specificity
   * adjustments used by \ref computeStyle.
   *
   * Only rules of each `<style>` element's own stylesheet are reported; rules loaded through
   * `@import` have no document source and are not indexed by \ref MatchedStyleRule::ruleIndex.
   * Match collection is complete, but source-range projection is resource-bounded. A matched rule
   * can therefore retain its stylesheet-local CSS ranges while its document source ranges are
   * absent. Individual source mapping through \ref mapStylesheetSourceRange remains exact.
   *
   * @param handle Entity handle to trace stylesheet matches for.
   * @param includeDeclarations Project declarations in addition to rule and selector ranges.
   * @param traversalBudget Optional shared selector-traversal budget across multiple queries.
   * @return Matched stylesheet rules in cascade scan order.
   */
  std::vector<MatchedStyleRule> collectMatchedStyleRules(
      EntityHandle handle, bool includeDeclarations = true,
      css::SelectorTraversalBudget* traversalBudget = nullptr) const;

  /**
   * Collect parsed selector branches and declarations from the complete cascade, including loaded
   * `@import` sheets. Output is bounded independently of selector traversal so callers can safely
   * retain the returned syntax trees.
   */
  MatchedStyleSelectorResult collectMatchedStyleSelectors(
      EntityHandle handle, css::SelectorTraversalBudget& traversalBudget,
      MatchedStyleDeclarationBudget& declarations) const;

  /// Number of stylesheet source indices constructed on this thread.
  static std::size_t StylesheetSourceIndexBuildsForTesting();

  /// Entries examined by stylesheet source-index cache lookups on this thread.
  static std::uint64_t StylesheetSourceIndexProbesForTesting();

  /// Entries examined by inline-style source-map lookups during custom-property provenance queries
  /// on this thread.
  static std::uint64_t InlineStyleSourceMapProbesForTesting();

  /// Map a decoded range in one embedded stylesheet to original document bytes.
  std::optional<SourceRange> mapStylesheetSourceRange(Registry& registry, Entity stylesheetEntity,
                                                      const SourceRange& cssRange) const;

  /// Check whether the prepared cascade contains a usable custom property.
  /// @param handle Element whose computed style is inspected.
  /// @param name Decoded, case-sensitive custom-property identifier.
  /// @return Whether the value exists, or \c std::nullopt if the source or style is unavailable.
  static std::optional<bool> preparedCustomPropertyHasValue(EntityHandle handle,
                                                            std::string_view name);
  /// Maximum defensive work accepted by the legacy one-name query.
  static constexpr std::size_t kMaximumCustomPropertyDeclarationQueryWork = 16 * 1024 * 1024;
  /// Resolve source provenance for multiple prepared custom properties with one work allowance.
  /// @param handle Element whose computed style supplies the values.
  /// @param names Custom-property identifiers in request order.
  /// @param maxWork Remaining query work available to the caller.
  /// @return Declaration name ranges and the batch query status.
  CustomPropertyDeclarationBatchResult findCustomPropertyDeclarations(
      EntityHandle handle, std::span<const std::string_view> names, std::size_t maxWork) const;

  /**
   * Find the author stylesheet rule at \p documentSourceOffset.
   *
   * If the offset is inside one selector-list entry, \ref
   * StyleRuleAtSourceOffset::selectorEntryIndex is set so callers can focus that selector branch.
   * If the offset is elsewhere inside the rule, such as a declaration block, the entry is unset and
   * the whole selector list is considered active.
   *
   * @param registry SVG document registry to inspect.
   * @param documentSourceOffset Offset in the SVG document source.
   * @return Stylesheet rule at \p documentSourceOffset, or \c std::nullopt.
   */
  std::optional<StyleRuleAtSourceOffset> findStyleRuleAtSourceOffset(
      Registry& registry, std::size_t documentSourceOffset) const;

  /**
   * Invalidate the computed style for a given entity.
   *
   * @param handle Entity handle to invalidate
   */
  void invalidateComputed(EntityHandle handle);

  /**
   * Invalidate cached computed styles for all selector subjects that may depend on an element's
   * interactive or link pseudo-class state (`:hover`, `:active`, `:focus`, `:focus-visible`,
   * `:focus-within`, `:link`, `:visited`, `:any-link`), including descendants (e.g., `g:hover
   * rect`), following siblings (e.g., `a:focus + rect`), ancestors, and `<use>` shadow instances.
   *
   * Call this after mutating or emplacing \ref PseudoClassStateComponent.
   *
   * @param handle Entity whose \ref PseudoClassStateComponent changed.
   */
  void invalidateForInteractiveStateChange(EntityHandle handle);

  /// Register the font faces of the stylesheets that apply, and their order of precedence.
  static void synchronizeDocumentFontFaces(Registry& registry);

  /**
   * Discard every cached computed style and its retained style budget, for changes that affect
   * selector matching across the whole document, such as reloaded stylesheet imports. Unlike
   * \ref RenderTreeState::needsFullStyleRecompute, this also covers styles computed by queries
   * before the render tree was first built.
   *
   * @param registry Registry containing the document.
   */
  static void discardComputedStyles(Registry& registry);

  /// If font metrics affected a computed font size, discard that cascade and require a full
  /// style pass. The caller must recompute before consuming the document's styles.
  static bool invalidateFontMetricStyles(Registry& registry);

  /** Refresh whole-document styles once for public pre-render queries after a non-local edit. */
  static void preparePendingStylesForPublicQuery(Registry& registry);

  /**
   * Discard every computed style and its retained style budget to restyle the whole document,
   * counted in \ref StyleCascadeCounters::fullClears. Style passes that follow with
   * \ref FullRestyle::ComputeMissing then compute every entity again, once.
   *
   * @param registry Registry containing the document.
   */
  static void discardComputedStylesForFullRestyle(Registry& registry);

  /// Inherit fallback values from an external-use computed parent without transferring specificity.
  /// Resolved ordinary host paint, retained only during the guarded occurrence.
  static ResolvedPaintServer externalHostPaint(Registry& registry, bool stroke);
  /// Record a refused inherited resource for the occurrence's static diagnostic.
  static void rejectExternalHostResource(Registry& registry);
  /// Local paints alone create child-registry resource shadow trees.
  static std::optional<PaintServer> localPaintForInstantiation(const ComputedStyleComponent& style,
                                                               bool stroke);

  /// Apply inherited values from an external parent in place while retaining local declaration
  /// precedence.
  /// @param properties Declarations in the referenced document, which receive the external-parent
  ///   fallback values.
  /// @param parent Computed declarations inherited from the referencing element.
  static void inheritExternalParent(PropertyRegistry& properties, const PropertyRegistry& parent);

  /**
   * Run one selective frame against a tentative warning sink.
   * @param registry Prepared document registry containing the style budget and dirty style slots.
   * @param warningSink Destination for warnings, updated only after the callback succeeds.
   * @param scheduler Scheduler forwarded to the style callback.
   * @param compute Non-null callback that computes the dirty frame styles and returns false when
   *   its pass must be abandoned, including budget refusal.
   * @return True after the callback succeeds and its warnings are committed. Returns false without
   *   committing tentative warnings when the callback declines the pass.
   */
  static bool computeEditedFrameStyles(
      Registry& registry, ParseWarningSink& warningSink, StylePassScheduler scheduler,
      bool (*compute)(Registry&, ParseWarningSink&, StylePassScheduler, bool (*)(const Registry&)));

  /**
   * Apply styles through the retained renderer after a selective edit scan.
   * @param registry Document registry containing the marked style targets.
   * @param warningSink Destination for accepted diagnostics.
   * @param scheduler Scheduler available to the style pass.
   * @return False when the edit requires a full render-tree rebuild.
   */
  using ApplyRetainedStyle = bool (*)(Registry& registry, ParseWarningSink& warningSink,
                                      StylePassScheduler scheduler);

  /**
   * Mark an admitted list of edited styles, recording the last rendered order when available.
   * @param registry Built document registry containing `RenderTreeState` and every affected entity.
   * @param affected Valid tree entities admitted by the edit analysis. An empty span is a no-op.
   * @param applyRetained Optional retained-update callback. A null callback selects ordinary
   *   style-cascade invalidation. An entity without a retained order also selects that path.
   */
  static void markEditedStyleTargets(Registry& registry, std::span<const Entity> affected,
                                     ApplyRetainedStyle applyRetained);

  /**
   * Schedule a bounded selective style pass for the union of old and new rule matches.
   * @param registry Built document registry eligible for a selective edit scan. A pending full
   *   rebuild/restyle, prior budget refusal, unsupported subtree boundary, or oversized scan makes
   *   the call decline.
   * @param removed Previous rules replaced or removed by the source edit.
   * @param added Replacement or inserted rules from the updated stylesheet.
   * @param applyRetained Optional retained-update callback forwarded to
   *   \ref markEditedStyleTargets. A null callback selects ordinary style-cascade invalidation.
   * @return True after the complete old-and-new scan marks every affected subtree. Returns false
   *   without clearing the matched-properties cache or marking styles when the caller must fully
   *   restyle.
   */
  static bool invalidateStylesheetRules(Registry& registry,
                                        std::span<const css::SelectorRule> removed,
                                        std::span<const css::SelectorRule> added,
                                        ApplyRetainedStyle applyRetained);

  /**
   * Returns true if any stylesheet loaded into \p registry contains an attribute selector that
   * could match an attribute with the given local name.
   *
   * Writing such an attribute changes selector matching, and can do so for elements other than
   * the one written (sibling combinators, descendant selectors), which per-entity dirty flags do
   * not track. Callers use this to decide whether an attribute write needs a whole-tree restyle.
   *
   * @param registry Document registry.
   * @param localName Attribute local name that is about to be written.
   */
  bool anyStylesheetUsesAttributeInSelector(Registry& registry, std::string_view localName) const;

  /// Relations affected by an attribute and any changed class tokens. Ancestors requires a
  /// full restyle because a relative selector can reach beyond the edited branch.
  static std::uint8_t styleEditDependencies(const Registry& registry, std::string_view attribute,
                                            std::span<const std::string_view> changedClasses);

  /// Whether this element can be restyled without rebuilding resource or text subtrees.
  static bool isStyleEditSubtreeBoundary(const Registry& registry, Entity entity);

  /// Comparable order inputs for local geometry and paint, or nullopt for a nonlocal style.
  static std::optional<uint32_t> retainedStyleOrder(const Registry& registry, Entity entity);

  /**
   * Invalidate the full style and reparse attributes.
   *
   * @param handle Entity handle to invalidate
   */
  void invalidateAll(EntityHandle handle);

private:
  struct PendingStyleDeclarations;
  struct RuleTrace;
  struct RuleTraces;
  class SerialCascade;

  /// Compute the style of every entity flagged \ref DirtyFlagsComponent::Style whose computed
  /// style was removed.
  void computeDirtyStyles(Registry& registry, ParseWarningSink& warningSink,
                          StylePassScheduler scheduler);
  /// Compute the style of every tree entity without a computed style.
  void computeMissingStyles(Registry& registry, ParseWarningSink& warningSink,
                            StylePassScheduler scheduler);
  static void applyStylesheetRules(const Registry& registry, Entity treeEntity, Entity dataEntity,
                                   StyleResourceBudget& styleBudget, StyleCascadeCounters& counters,
                                   MatchedPropertiesKey& cacheKey, const StyleComponent* local,
                                   ParseWarningSink& warningSink,
                                   PendingStyleDeclarations& declarations, RuleTrace* capture,
                                   RuleTrace* replay, StyleAncestorFilter* ancestorFilter,
                                   CascadeAncestorFilter* testFilter,
                                   const DocumentLayerOrder* layers);
  static void inheritComputedParent(const Registry& registry, Entity entity, Entity parent,
                                    PropertyRegistry& properties, ComputedStyleComponent& computed,
                                    ParseWarningSink& warningSink, SerialCascade* serial);
  static void resolveComputedParentFonts(const Registry& registry, Entity entity, Entity parent,
                                         PropertyRegistry& properties, StagedRecords* staging);
  static void inheritProperties(const Registry& registry, Entity parent,
                                PropertyRegistry& properties);
  static void resolveRelativeFontProperties(const Registry& registry, Entity parent,
                                            PropertyRegistry& properties);
  /// Inherit the parent's map and resolve local values in canonical order.
  static bool computeCustomProperties(ComputedStyle& record, const ComputedStyleComponent* parent,
                                      CascadePass& pass, ParseWarningSink& warnings);

  static bool resolveComputedVariables(ComputedStyle& record, const ComputedStyleComponent* parent,
                                       CascadePass& pass, ParseWarningSink& warnings);
  static bool resolvePendingVariables(ComputedStyle& record, CascadePass& pass,
                                      ParseWarningSink& warnings);

  static void computePropertiesInto(const Registry& registry, Entity entity,
                                    ComputedStyleComponent& computedStyle, CascadePass& pass,
                                    ParseWarningSink& warningSink, SerialCascade* serial,
                                    RuleTrace* capture = nullptr,
                                    ParseWarningSink* workerAfter = nullptr,
                                    RuleTrace* replay = nullptr);
};

}  // namespace donner::svg::components
