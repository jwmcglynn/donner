#pragma once
/// @file

#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <ostream>
#include <span>
#include <vector>

#include "donner/base/Utils.h"
#include "donner/css/ComponentValue.h"
#include "donner/css/Declaration.h"
#include "donner/css/FontFace.h"
#include "donner/css/Selector.h"

namespace donner::css {

/// One layer segment in the sheet's local layer tree.
using LayerId = std::uint16_t;
/// The implicit sheet root and layer identity of unlayered rules.
inline constexpr LayerId kUnlayered = std::numeric_limits<LayerId>::max();

/// One `@media` rule or `@import` media query list in the sheet.
using ConditionId = std::uint16_t;
/// Condition identity of content that always applies.
inline constexpr ConditionId kUnconditional = std::numeric_limits<ConditionId>::max();

/// A layer name segment, scoped to its parent in the same sheet.
struct LayerNode {
  LayerId parent;  //!< Sheet-local parent, or the implicit root.
  RcString name;   //!< Exact decoded identifier. Empty denotes a new anonymous layer.
};

/// Source-order layer declarations and retained import positions.
struct LayerEvent {
  /// An explicit statement, a block, or a retained import.
  enum class Kind { Statement, Block, Import };
  Kind kind;
  std::uint32_t index;  //!< LayerId for a declaration, or index in Stylesheet::imports().
  ConditionId condition = kUnconditional;  //!< Media condition the event depends on.
};

/// Immutable sheet-local layer syntax, allocated only for a sheet that uses layers.
struct StylesheetLayers {
  std::vector<LayerNode> nodes;
  std::vector<LayerEvent> events;
  /// Sheet-local layer of each font face, populated only when a face is layered.
  std::vector<LayerId> fontFaceLayers;
};

/// Qualified rule indices replaced by a verified text splice. The two counts refer to the
/// previous and updated stylesheet respectively; unaffected suffix rules may shift.
struct EditedRuleWindow {
  std::size_t oldBegin;
  std::size_t oldCount;
  std::size_t newBegin;
  std::size_t newCount;
};

/**
 * A rule in a stylesheet, which consists of a selector and a list of declarations.
 *
 * For example, the following is a valid rule:
 * ```
 * path.withColor {
 *   fill: red;
 *   stroke: blue;
 * }
 * ```
 *
 * The selector is `path.withColor`, and the declarations are `fill: red` and `stroke: blue`.
 */
struct SelectorRule {
  Selector selector;                      ///< Selector for this rule.
  std::vector<Declaration> declarations;  ///< Declarations for this rule.
  SourceRange ruleSourceRange{FileOffset::Offset(0),
                              FileOffset::Offset(0)};  ///< Rule range in local CSS source.
  SourceRange selectorSourceRange{
      FileOffset::Offset(0), FileOffset::Offset(0)};  ///< Full selector range in local CSS source.
  std::vector<SourceRange>
      selectorEntrySourceRanges;           ///< Per-entry selector ranges in local CSS source.
  LayerId layer = kUnlayered;              //!< Sheet-local cascade layer.
  ConditionId condition = kUnconditional;  //!< Innermost media condition around the rule.
  bool blockClosedAtEof = false;           //!< No closing brace was authored for the rule block.

  /**
   * Output a human-readable representation of the delector to a stream.
   *
   * @param os Output stream.
   * @param rule SelectorRule to output.
   */
  friend std::ostream& operator<<(std::ostream& os, const SelectorRule& rule) {
    os << rule.selector << " {\n";
    for (const auto& declaration : rule.declarations) {
      os << declaration << "\n";
    }
    return os << "}\n";
  }
};

/**
 * An `@import` rule retained by the stylesheet parser, such as `@import url("theme.css");`.
 *
 * Imports whose `supports()` condition is false are dropped by the parser, and so are imports that
 * appear after another rule, with a diagnostic. The parser never resolves or fetches the URL;
 * loading is the responsibility of the document that owns the stylesheet.
 */
struct ImportRule {
  /// URL of the imported stylesheet, exactly as authored (unresolved).
  RcString url;

  /// Source position of the `@` token in the local CSS source.
  FileOffset sourceOffset = FileOffset::EndOfString();

  LayerId layer = kUnlayered;              //!< Optional named or anonymous import layer.
  ConditionId condition = kUnconditional;  //!< Media query list of the import, if any.

  /// Equality operator.
  bool operator==(const ImportRule& other) const = default;
};

/**
 * Everything a stylesheet with media conditions contains, whether or not it currently applies.
 *
 * Allocated only for a sheet that has media conditions. \ref Stylesheet exposes the subset whose
 * conditions hold, so consumers of a stylesheet never look at conditions themselves.
 */
struct ConditionalStylesheetContent {
  /// A media query list, which applies only where its enclosing condition also holds.
  struct Condition {
    ConditionId parent = kUnconditional;  //!< Enclosing condition, which has a smaller index.
    std::vector<ComponentValue> query;    //!< Media query list.
  };

  std::vector<Condition> conditions;               //!< Conditions, indexed by \ref ConditionId.
  std::vector<SelectorRule> rules;                 //!< Every rule in source order.
  std::vector<FontFace> fontFaces;                 //!< Every font face in source order.
  std::vector<ConditionId> fontFaceConditions;     //!< Condition of each entry in \ref fontFaces.
  std::vector<ImportRule> imports;                 //!< Every retained import in source order.
  std::shared_ptr<const StylesheetLayers> layers;  //!< Layer syntax of the whole sheet.
};

/**
 * A CSS stylesheet, which is a list of rules. This is created by the parser, from the \ref
 * CSS::ParseStylesheet() API.
 */
class Stylesheet {
public:
  /// Resource-limit accounting produced while parsing an untrusted stylesheet.
  struct SecurityStats {
    std::size_t rules = 0;
    std::size_t declarations = 0;
    std::size_t componentValues = 0;
    bool rejected = false;
    /// An import directive appeared, including one rejected by its position or conditions.
    bool hasImportRule = false;
    /// An `@media` or `@supports` rule appeared, including one whose condition is false.
    bool hasConditionalRule = false;
    /// A nested style rule or nested at-rule appeared inside a style rule block.
    bool hasNestedRule = false;
    /// A `@namespace` rule appeared, including a rejected one.
    bool hasNamespaceRule = false;
    /// Raw top-level entries charged by RuleParser, including ignored rules.
    std::size_t rawRules = 0;
  };

  /// Maximum declarations retained across one stylesheet.
  static constexpr std::size_t kMaximumDeclarations = 16 * 1024;
  /// Maximum distinct layer nodes and path depth in one sheet.
  static constexpr std::size_t kMaximumLayers = 4096;
  static constexpr std::size_t kMaximumLayerDepth = 32;
  /// Maximum nesting depth for style rules and nested conditional/layer blocks.
  static constexpr std::size_t kMaximumNestingDepth = 32;
  /// Maximum simple-selector nodes produced when expanding nested `&` selectors.
  static constexpr std::size_t kMaximumExpandedSelectorNodes = 4096;

  /// Default constructor.
  Stylesheet() = default;

  /**
   * Construct a stylesheet from a list of rules.
   *
   * @param rules List of rules, ownership is taken.
   * @param fontFaces Optional list of `@font-face` declarations, ownership is taken.
   */
  explicit Stylesheet(std::vector<SelectorRule>&& rules, std::vector<FontFace>&& fontFaces = {})
      : Stylesheet(std::move(rules), std::move(fontFaces), SecurityStats{}) {}

  /** Construct a stylesheet with parser resource-limit accounting. */
  Stylesheet(std::vector<SelectorRule>&& rules, std::vector<FontFace>&& fontFaces,
             SecurityStats securityStats)
      : rules_(std::move(rules)), fontFaces_(std::move(fontFaces)), securityStats_(securityStats) {}

  /** Construct a stylesheet with retained `@import` rules and parser accounting. */
  Stylesheet(std::vector<SelectorRule>&& rules, std::vector<FontFace>&& fontFaces,
             std::vector<ImportRule>&& imports, SecurityStats securityStats,
             std::shared_ptr<const StylesheetLayers> layers = nullptr)
      : rules_(std::move(rules)),
        fontFaces_(std::move(fontFaces)),
        imports_(std::move(imports)),
        layers_(std::move(layers)),
        securityStats_(securityStats) {}

  /**
   * Construct a stylesheet with media conditions. Nothing in it applies until
   * \ref selectConditions decides which conditions hold.
   */
  Stylesheet(std::shared_ptr<const ConditionalStylesheetContent> content,
             SecurityStats securityStats)
      : conditional_(std::move(content)), securityStats_(securityStats) {}

  // Copyable and moveable.
  /// Copy constructor.
  Stylesheet(const Stylesheet&) = default;
  /// Copy assignment operator.
  Stylesheet& operator=(const Stylesheet&) = default;
  /// Move constructor.
  Stylesheet(Stylesheet&&) noexcept = default;
  /// Move assignment operator.
  Stylesheet& operator=(Stylesheet&&) noexcept = default;

  /// Destructor.
  ~Stylesheet() = default;

  /**
   * Get the list of rules in this stylesheet that apply, leaving out those in `@media` rules whose
   * condition does not hold.
   */
  std::span<const SelectorRule> rules() const UTILS_LIFETIME_BOUND { return rules_; }

  /**
   * Get the rules in this stylesheet including those in `@media` rules whose condition does not
   * hold, in source order.
   */
  std::span<const SelectorRule> rulesInAnyMedia() const UTILS_LIFETIME_BOUND {
    return conditional_ ? std::span<const SelectorRule>(conditional_->rules) : rules();
  }

  /**
   * Return the source-order index in \ref rulesInAnyMedia corresponding to the active rule at
   * \p activeRuleIndex in \ref rules.
   */
  std::size_t sourceRuleIndex(std::size_t activeRuleIndex) const {
    return conditional_ ? activeRuleIndices_[activeRuleIndex] : activeRuleIndex;
  }

  /// Media conditions and the content they govern, or null for a sheet without media conditions.
  const ConditionalStylesheetContent* conditionalContent() const UTILS_LIFETIME_BOUND {
    return conditional_.get();
  }

  /**
   * Choose which media conditions hold, updating \ref rules, \ref fontFaces, \ref imports and
   * \ref layers. Does nothing for a sheet without media conditions.
   *
   * @param matches Evaluates one media query list.
   * @return True if the content that applies may have changed.
   */
  bool selectConditions(const std::function<bool(std::span<const ComponentValue> query)>& matches);

  /**
   * Get the list of `@font-face` rules in this stylesheet that apply.
   */
  std::span<const FontFace> fontFaces() const UTILS_LIFETIME_BOUND { return fontFaces_; }

  /**
   * Edit every `@font-face` rule, including those that do not currently apply, for example to
   * resolve relative source URLs against the URL a stylesheet was loaded from.
   *
   * @param edit Called with each font face to edit. Must have the same effect on equal font faces.
   */
  void editFontFaces(const std::function<void(FontFace&)>& edit);

  /**
   * Get the `@import` rules of this stylesheet that apply, in source order. Imported rules precede
   * this stylesheet's own \ref rules in the cascade.
   */
  std::span<const ImportRule> imports() const UTILS_LIFETIME_BOUND { return imports_; }

  /// Layer syntax in source order. A null value leaves ordinary imports in imports() order.
  const StylesheetLayers* layers() const UTILS_LIFETIME_BOUND { return layers_.get(); }

  /// Local layer of the font face at this position, or the implicit sheet layer.
  LayerId fontFaceLayer(std::size_t position) const {
    return layers_ && position < layers_->fontFaceLayers.size() ? layers_->fontFaceLayers[position]
                                                                : kUnlayered;
  }

  /// Return resource-limit accounting from parsing this stylesheet.
  const SecurityStats& securityStats() const { return securityStats_; }

  /**
   * Output a human-readable representation of the stylesheet to a stream.
   *
   * @param os Output stream.
   * @param stylesheet Stylesheet to output.
   */
  friend std::ostream& operator<<(std::ostream& os, const Stylesheet& stylesheet) {
    for (const auto& rule : stylesheet.rules()) {
      os << rule << "\n";
    }
    return os;
  }

private:
  std::vector<SelectorRule> rules_;
  std::vector<FontFace> fontFaces_;
  std::vector<ImportRule> imports_;
  std::shared_ptr<const StylesheetLayers> layers_;
  /// Source of the fields above in a sheet with media conditions, otherwise null.
  std::shared_ptr<const ConditionalStylesheetContent> conditional_;
  /// Conditions that hold, as last chosen by \ref selectConditions.
  std::vector<bool> activeConditions_;
  /// Source-order indices in `conditional_->rules` for each active rule in `rules_`.
  std::vector<std::size_t> activeRuleIndices_;
  SecurityStats securityStats_;
};

}  // namespace donner::css
