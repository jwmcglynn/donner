#pragma once

#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <utility>
/// @file

#include "donner/base/EcsRegistry.h"
#include "donner/svg/components/ElementTypeComponent.h"
#include "donner/svg/properties/PropertyRegistry.h"

namespace donner::svg::components {

/**
 * Host-supplied interactive and link pseudo-class state for an element (`:hover`, `:active`,
 * `:focus`, `:focus-visible`, `:visited`).
 *
 * Mutating or emplacing this component does not automatically invalidate cached computed styles.
 * Because selectors such as `g:hover rect`, `a:focus + rect`, and `g:focus-within rect` can make
 * descendants, following siblings, ancestors, or shadow instances depend on this element's state,
 * callers must call \ref StyleSystem::invalidateForInteractiveStateChange on the mutated element.
 */
struct PseudoClassStateComponent {
  bool hovered = false;       //!< Element matches `:hover`.
  bool active = false;        //!< Element matches `:active`.
  bool focused = false;       //!< Element matches `:focus` (and ancestors match `:focus-within`).
  bool focusVisible = false;  //!< Element matches `:focus-visible`.
  bool visited = false;       //!< Hyperlink element matches `:visited` instead of `:link`.
};

/**
 * Contains properties the `style=""` attribute for an element, local to the element. This is used
 * during the CSS cascade, which stores the final element style in \ref ComputedStyleComponent.
 */
struct StyleComponent {
  /// Limit initial storage for this large component while retaining paged pointer stability.
  static constexpr std::size_t page_size = 64;

  StyleComponent() = default;
  StyleComponent(const StyleComponent& other)
      : styleParseRejected(other.styleParseRejected),
        properties_(other.properties_),
        presentationProperties_(other.presentationProperties_ ? std::make_unique<PropertyRegistry>(
                                                                    *other.presentationProperties_)
                                                              : nullptr),
        declarationHash_(other.declarationHash_),
        empty_(other.empty_),
        hasStyleAttribute_(other.hasStyleAttribute_) {}
  StyleComponent& operator=(const StyleComponent& other) {
    if (this != &other) {
      styleParseRejected = other.styleParseRejected;
      properties_ = other.properties_;
      presentationProperties_ =
          other.presentationProperties_
              ? std::make_unique<PropertyRegistry>(*other.presentationProperties_)
              : nullptr;
      declarationHash_ = other.declarationHash_;
      empty_ = other.empty_;
      hasStyleAttribute_ = other.hasStyleAttribute_;
    }
    return *this;
  }
  StyleComponent(StyleComponent&&) noexcept = default;
  StyleComponent& operator=(StyleComponent&&) noexcept = default;
  ~StyleComponent() = default;

  /// Parsed local declarations, including presentation attributes.
  const PropertyRegistry& properties() const { return properties_; }

  /// Hash of the exact local declaration key; oversize local keys bypass the cache.
  std::optional<std::size_t> declarationHash() const { return declarationHash_; }

  /// Whether the local declaration key is identical to an absent style component.
  bool hasEmptyDeclarations() const { return empty_; }

  /// Change typed declarations and update the lookup hash after the mutation.
  template <typename F>
  void editProperties(F&& edit) {
    edit(properties_);
    refreshDeclarationHash();
  }

  /// Remove one presentation declaration and update the lookup hash when it changes.
  PropertyRegistry::PresentationAttributeClear clearPresentationAttribute(std::string_view name) {
    using Clear = PropertyRegistry::PresentationAttributeClear;
    const Clear propertiesResult = properties_.clearPresentationAttribute(name);
    Clear presentationResult = Clear::NotSet;
    if (presentationProperties_) {
      presentationResult = presentationProperties_->clearPresentationAttribute(name);
    }
    if (propertiesResult == Clear::Cleared) {
      refreshDeclarationHash();
      return Clear::Cleared;
    }
    if (presentationResult == Clear::Cleared) {
      return Clear::Cleared;
    }
    return propertiesResult;
  }
  /// Remove the prior variable when a typed presentation setter replaces it.
  void discardPendingPresentationVariable(std::string_view name) {
    if (presentationProperties_) {
      presentationProperties_->discardPendingPresentationVariable(name);
    }
    if (properties_.discardPendingPresentationVariable(name)) {
      refreshDeclarationHash();
    }
  }

  /// True when the most recent inline-style parse exceeded its resource budget.
  bool styleParseRejected = false;

  /**
   * Sets the properties from the value of the element's `style=""` attribute, replacing the
   * prior `style=""` contribution on this element. Presentation-attribute-origin properties
   * (e.g. `fill="red"`) and author-stylesheet properties are left intact - the replacement
   * is scoped to declarations previously tagged with
   * \ref css::Specificity::StyleAttribute().
   *
   * Safe to call from the SVG parse pipeline (where presentation attributes may already
   * be in the registry) and from the editor's text-edit rewrite path.
   *
   * Callers that want to *merge* new declarations into an existing `style=""` - e.g. a
   * tool that toggles one property - should use \ref updateStyle instead.
   *
   * @param style The value of the `style` attribute.
   */
  bool setStyle(std::string_view style) {
    if (presentationProperties_) {
      PropertyRegistry candidate = *presentationProperties_;
      if (!style.empty() && !candidate.parseStyle(style)) {
        styleParseRejected = true;
        return false;
      }
      properties_ = std::move(candidate);
      if (style.empty()) {
        presentationProperties_.reset();
        hasStyleAttribute_ = false;
      } else {
        hasStyleAttribute_ = true;
      }
      refreshDeclarationHash();
      styleParseRejected = false;
      return true;
    }

    if (!hasStyleAttribute_ && !empty_) {
      if (style.empty()) {
        styleParseRejected = false;
        return true;
      }
      PropertyRegistry candidate = properties_;
      if (!candidate.parseStyle(style)) {
        styleParseRejected = true;
        return false;
      }
      presentationProperties_ = std::make_unique<PropertyRegistry>(std::move(properties_));
      properties_ = std::move(candidate);
      hasStyleAttribute_ = true;
      refreshDeclarationHash();
      styleParseRejected = false;
      return true;
    }

    PropertyRegistry candidate = properties_;
    candidate.clearStyleAttributeProperties();
    if (!candidate.parseStyle(style)) {
      styleParseRejected = true;
      return false;
    }
    properties_ = std::move(candidate);
    hasStyleAttribute_ = !style.empty();
    refreshDeclarationHash();
    styleParseRejected = false;
    return true;
  }

  /**
   * Updates the properties from the value of the element's `style=""` attribute, adding new
   * properties or updating existing ones. Does not remove existing `style=""` attribute
   * information.
   *
   * @param style The update style to apply, as a CSS style string (e.g. "fill:red;").
   */
  bool updateStyle(std::string_view style) {
    if (!presentationProperties_ && !hasStyleAttribute_ && !empty_) {
      PropertyRegistry candidate = properties_;
      if (!candidate.parseStyle(style)) {
        styleParseRejected = true;
        return false;
      }
      if (!style.empty()) {
        presentationProperties_ = std::make_unique<PropertyRegistry>(std::move(properties_));
        properties_ = std::move(candidate);
        hasStyleAttribute_ = true;
      }
      refreshDeclarationHash();
      styleParseRejected = false;
      return true;
    }

    const bool accepted = properties_.parseStyle(style);
    if (accepted && !style.empty()) {
      hasStyleAttribute_ = true;
    }
    refreshDeclarationHash();
    styleParseRejected = !accepted;
    return accepted;
  }

  /**
   * Tries to set a common presentation attribute (fill, stroke, opacity, transform, etc.).
   *
   * For element-specific attributes (cx, cy, r, d, etc.), callers should also invoke
   * \c parser::ParsePresentationAttribute separately.
   *
   * @param handle The entity to set the attribute on.
   * @param name The name of the attribute.
   * @param value The value of the attribute.
   * @return \c true if the attribute was set, \c false if the attribute was not recognized.
   */
  ParseResult<bool> trySetPresentationAttribute(EntityHandle handle, std::string_view name,
                                                std::string_view value) {
    if (hasStyleAttribute_ && PropertyRegistry::isPresentationAttributeName(name)) {
      PropertyRegistry* target = presentationProperties_.get();
      std::unique_ptr<PropertyRegistry> staged;
      if (target == nullptr) {
        staged = std::make_unique<PropertyRegistry>();
        target = staged.get();
      }
      auto presentationResult = target->parsePresentationAttribute(name, value, EntityHandle());
      if (presentationResult.hasError()) {
        return presentationResult;
      }
      if (presentationResult.result()) {
        if (staged) {
          presentationProperties_ = std::move(staged);
        }
        std::ignore = properties_.parsePresentationAttribute(name, value, handle);
        refreshDeclarationHash();
        return true;
      }
    }

    auto result = properties_.parsePresentationAttribute(name, value, handle);
    if (presentationProperties_ && result.hasResult() && result.result()) {
      presentationProperties_->discardPendingPresentationVariable(name);
    }
    refreshDeclarationHash();
    return result;
  }

private:
  void refreshDeclarationHash() {
    const auto key = properties_.localDeclarationKey();
    empty_ = key && key->empty();
    declarationHash_ = key ? std::optional(std::hash<std::string_view>{}(*key)) : std::nullopt;
  }

  PropertyRegistry properties_;
  std::unique_ptr<PropertyRegistry> presentationProperties_;
  std::optional<std::size_t> declarationHash_{std::hash<std::string_view>{}("")};
  bool empty_ = true;
  bool hasStyleAttribute_ = false;
};

}  // namespace donner::svg::components

DONNER_DECLARE_ECS_STORAGE_EXTERN(::donner::svg::components::StyleComponent)
