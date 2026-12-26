#pragma once
/// @file

#include <cstdint>
#include <memory>
#include <optional>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "donner/base/DomError.h"
#include "donner/base/EcsRegistry.h"
#include "donner/base/Expected.h"
#include "donner/base/ParseDiagnostic.h"
#include "donner/base/RcString.h"
#include "donner/base/SmallVector.h"
#include "donner/base/Utils.h"
#include "donner/base/xml/XMLQualifiedName.h"
#include "donner/svg/ElementType.h"
#include "donner/svg/SVGDocumentHandle.h"
#include "donner/svg/core/TransformFunction.h"
#include "donner/svg/properties/PaintServer.h"

namespace donner {

// Forward declaration, #include "donner/base/ParseResult.h"
template <typename T>
class ParseResult;

}  // namespace donner

namespace donner::css {
class SelectorTraversalBudget;
}  // namespace donner::css

namespace donner::editor {

class AsyncSVGDocument;
class CapturedPresentation;

}  // namespace donner::editor

namespace donner::svg {

// Forward declaration, #include "donner/svg/SVGDocument.h"
class SVGDocument;

// Forward declaration, #include "donner/svg/properties/PropertyRegistry.h"
class PropertyRegistry;

// Forward declaration, #include "donner/svg/DonnerController.h"
class DonnerController;

namespace components {

struct NodeExternalRefState;

}  // namespace components

namespace parser {

// Forward declaration, for friend internal data access.
class SVGParserImpl;

}  // namespace parser

namespace details {

// Forward declaration, for friend access to element factories.
class ElementFactory;

}  // namespace details

/**
 * Lifetime-aware reference to an SVG element entity.
 *
 * `ElementAnchor` retains the owning document storage and records the entity generation observed
 * when the public DOM wrapper was created. Callers resolve it to an \ref EntityHandle only when
 * they need to touch ECS storage.
 */
class ElementAnchor {
public:
  /// Construct an empty anchor.
  ElementAnchor() = default;

  /**
   * Construct an anchor from an entity handle.
   *
   * @param handle Entity handle to retain.
   */
  explicit ElementAnchor(EntityHandle handle);

  /// Copy constructor, retaining another public reference.
  ElementAnchor(const ElementAnchor& other);

  /// Move constructor, transferring the public reference.
  ElementAnchor(ElementAnchor&& other) noexcept;

  /// Destructor, releasing the public reference.
  ~ElementAnchor() noexcept;

  /// Copy assignment, retaining another public reference.
  ElementAnchor& operator=(const ElementAnchor& other);

  /// Move assignment, transferring the public reference.
  ElementAnchor& operator=(ElementAnchor&& other) noexcept;

  /// Resolve this anchor to an \ref EntityHandle.
  EntityHandle resolve() const;

  /// Resolve this anchor without checking for a scoped document access guard.
  EntityHandle unsafeResolve() const;

  /// Resolve this anchor for existing internal APIs that still accept \ref EntityHandle.
  operator EntityHandle() const { return resolve(); }

  /// Returns true if this anchor currently resolves to a live entity.
  bool valid() const { return resolve().valid(); }

  /// Returns true if this anchor is non-empty.
  explicit operator bool() const { return documentHandle_ && entity_ != entt::null; }

  /// Get the retained document registry.
  Registry* registry() const {
    assertScopedEntityHandleAccessAllowed();
    return unsafeRegistry();
  }

  /// Get the retained document registry without checking for a scoped access guard.
  Registry* unsafeRegistry() const {
    return documentHandle_ ? &documentHandle_->registry() : nullptr;
  }

  /// Acquire read access to this anchor's document.
  DocumentReadAccess readAccess() const {
    UTILS_RELEASE_ASSERT_MSG(documentHandle_, "SVGElement has no document state");
    return documentHandle_->read();
  }

  /// Acquire write access to this anchor's document.
  DocumentWriteAccess writeAccess() const {
    UTILS_RELEASE_ASSERT_MSG(documentHandle_, "SVGElement has no document state");
    return documentHandle_->write();
  }

  /**
   * Acquire batched write access to this anchor's document.
   *
   * @param commitOnScopeExit If true, commit one mutation revision when the batch leaves scope.
   */
  DocumentMutationBatch mutationBatch(bool commitOnScopeExit = true) const;

  /// Assert that legacy raw ECS access is scoped when required by the document mode.
  void assertScopedEntityHandleAccessAllowed() const;

  /// Get the referenced entity id.
  Entity entity() const { return entity_; }

  /// Get the entity generation observed when this anchor was created.
  std::uint32_t generation() const { return generation_; }

  /// Test whether the resolved entity has all requested components.
  template <typename... Type>
  bool all_of() const {
    return resolve().all_of<Type...>();
  }

  /// Get a component from the resolved entity.
  template <typename Type>
  const Type& get() const {
    return resolve().get<Type>();
  }

  /// Get a mutable component from the resolved entity.
  template <typename Type>
  Type& get(DocumentWriteAccess& access) const {
    UTILS_RELEASE_ASSERT_MSG(documentHandle_.get() == &access.documentState(),
                             "ElementAnchor write access belongs to a different document");
    return EntityHandle(access.registry(), entity_).get<Type>();
  }

  /// Get a component pointer from the resolved entity, or null if it is absent.
  template <typename Type>
  const Type* try_get() const {
    return resolve().try_get<Type>();
  }

  /// Get a mutable component pointer from the resolved entity, or null if it is absent.
  template <typename Type>
  Type* try_get(DocumentWriteAccess& access) const {
    UTILS_RELEASE_ASSERT_MSG(documentHandle_.get() == &access.documentState(),
                             "ElementAnchor write access belongs to a different document");
    return EntityHandle(access.registry(), entity_).try_get<Type>();
  }

  /// Emplace a component on the resolved entity.
  template <typename Type, typename... Args>
  Type& emplace(DocumentWriteAccess& access, Args&&... args) const {
    UTILS_RELEASE_ASSERT_MSG(documentHandle_.get() == &access.documentState(),
                             "ElementAnchor write access belongs to a different document");
    return EntityHandle(access.registry(), entity_).emplace<Type>(std::forward<Args>(args)...);
  }

  /// Get or emplace a component on the resolved entity.
  template <typename Type, typename... Args>
  Type& get_or_emplace(DocumentWriteAccess& access, Args&&... args) const {
    UTILS_RELEASE_ASSERT_MSG(documentHandle_.get() == &access.documentState(),
                             "ElementAnchor write access belongs to a different document");
    return EntityHandle(access.registry(), entity_)
        .get_or_emplace<Type>(std::forward<Args>(args)...);
  }

  /// Emplace or replace a component on the resolved entity.
  template <typename Type, typename... Args>
  Type& emplace_or_replace(DocumentWriteAccess& access, Args&&... args) const {
    UTILS_RELEASE_ASSERT_MSG(documentHandle_.get() == &access.documentState(),
                             "ElementAnchor write access belongs to a different document");
    return EntityHandle(access.registry(), entity_)
        .emplace_or_replace<Type>(std::forward<Args>(args)...);
  }

  /// Remove components from the resolved entity.
  template <typename... Type>
  decltype(auto) remove(DocumentWriteAccess& access) const {
    UTILS_RELEASE_ASSERT_MSG(documentHandle_.get() == &access.documentState(),
                             "ElementAnchor write access belongs to a different document");
    return EntityHandle(access.registry(), entity_).remove<Type...>();
  }

  /// Compare two anchors by document storage and entity id.
  friend bool operator==(const ElementAnchor& lhs, const ElementAnchor& rhs) {
    return lhs.documentHandle_ == rhs.documentHandle_ && lhs.entity_ == rhs.entity_;
  }

  /// Compare two anchors by document storage and entity id.
  friend bool operator!=(const ElementAnchor& lhs, const ElementAnchor& rhs) {
    return !(lhs == rhs);
  }

private:
  void release() noexcept;

  SVGDocumentHandle documentHandle_;
  std::shared_ptr<components::NodeExternalRefState> externalRefs_;
  Entity entity_ = entt::null;
  std::uint32_t generation_ = 0;
};

/**
 * Represents a single SVG element (e.g., `<rect>`, `<circle>`, `<g>`, `<text>`, etc.) within an
 * \ref SVGDocument.
 *
 * SVGElement provides a DOM-like API for traversing the document tree (`parentElement()`,
 * `firstChild()`, `nextSibling()`), querying and setting attributes (`getAttribute()`,
 * `setAttribute()`), and modifying the tree structure (`appendChild()`, `removeChild()`).
 *
 * Elements are lightweight value types - copying an SVGElement creates another handle to the same
 * underlying element, not a deep copy. Use `isa<Derived>()` and `cast<Derived>()` to work with
 * element-specific APIs (e.g., `SVGCircleElement`, `SVGPathElement`).
 *
 * For advanced queries like hit-testing, see `DonnerController`.
 *
 * @see \ref SVGDocument
 */
class SVGElement {
  friend class donner::editor::AsyncSVGDocument;
  friend class donner::editor::CapturedPresentation;
  friend class DonnerController;
  friend class SVGUseElement;
  friend class SVGDocument;
  friend std::optional<ParseDiagnostic> ApplyLoadedCommonAttribute(
      SVGElement& element, const xml::XMLQualifiedNameRef& name, std::string_view value,
      bool* consumedAsPresentationAttribute);
  friend void RemoveLoadedCommonAttribute(SVGElement& element,
                                          const xml::XMLQualifiedNameRef& name);

protected:
  /**
   * Internal constructor to create an SVGElement from an \ref donner::EntityHandle.
   *
   * To create an SVGElement, use the static \c Create methods on the derived class, such as
   * \ref donner::svg::SVGCircleElement::Create.
   *
   * @param handle EntityHandle to wrap.
   */
  explicit SVGElement(EntityHandle handle);

  /**
   * Wrap an arbitrary existing entity as a generic \ref SVGElement.
   *
   * Unlike the protected constructor (which the language only permits for constructing a base
   * subobject), this lets a derived class produce a standalone \ref SVGElement reference to
   * *another* entity - e.g. wrapping a glyph's source `<tspan>` so callers can read its computed
   * style. The entity must belong to \p handle's document.
   *
   * @param handle EntityHandle to wrap.
   */
  static SVGElement CreateFromEntityHandle(EntityHandle handle) { return SVGElement(handle); }

public:
  /**
   * Create an element by tag name, matching the DOM `createElementNS` with the SVG namespace. To
   * create an element of a type known at compile time, use the static \c Create method of that
   * type, such as \ref donner::svg::SVGCircleElement::Create.
   *
   * The new element is in the SVG namespace, has no attributes and has no parent. Its type is the
   * one the parser would give it:
   *
   * | \p tagName | Result |
   * | --- | --- |
   * | `"rect"` | An \ref SVGRectElement |
   * | `{"svg", "rect"}` | An \ref SVGRectElement that keeps its `svg:` prefix in \ref tagName |
   * | `"RECT"` or `"unknown"` | An \ref SVGUnknownElement, since names are case-sensitive |
   * | `"svg:rect"`, `"a b"` or `""` | \c std::nullopt, since this is not a valid local name |
   *
   * Names follow the XML rules, so that the element can be written to a file. The DOM also accepts
   * some names that XML does not, such as `a=b`.
   *
   * In a document that was parsed from source, inserting the element writes its tag name to the
   * source as it is, so a prefix must be declared at that place.
   *
   * @param document Containing document.
   * @param tagName Tag name, with an optional namespace prefix.
   * @return The new element, \ref DomErrorType::InvalidCharacterError if \p tagName is not a valid
   * XML name, or \ref DomErrorType::NamespaceError if it uses the reserved `xml` or `xmlns` prefix
   * or is `xmlns`.
   */
  static Expected<SVGElement, DomError> CreateElement(SVGDocument& document,
                                                      const xml::XMLQualifiedNameRef& tagName);

  /// Create another reference to the same SVGElement.
  SVGElement(const SVGElement& other);

  /// Move constructor.
  SVGElement(SVGElement&& other) noexcept;

  /// Destructor.
  ~SVGElement() noexcept;

  /// Create another reference to the same SVGElement.
  SVGElement& operator=(const SVGElement& other);

  /// Move assignment operator.
  SVGElement& operator=(SVGElement&& other) noexcept;

  /// Get the ElementType for known XML element types.
  ElementType type() const;

  /// Get the ElementType if this handle still has SVG element identity.
  std::optional<ElementType> tryType() const;

  /// Get the owning XML qualified tag name for this element.
  xml::XMLQualifiedName tagName() const;

  /// Get the owning XML qualified tag name if this handle still has XML tree identity.
  std::optional<xml::XMLQualifiedName> tryTagName() const;

  /// Returns true if this is a known element type, returns false if this is an
  /// \ref donner::svg::SVGUnknownElement.
  bool isKnownType() const;

  /**
   * Returns the underlying ECS entity identifier without accessing the document registry.
   *
   * This is an advanced/internal ECS escape hatch. Unlike \ref entityHandle() and
   * \ref unsafeEntityHandle(), it reads only the stored entity ID and never touches the
   * registry's entity or component tables, so it is safe to call from another thread while the
   * document registry is being prepared or rendered.
   */
  Entity entity() const { return handle_.entity(); }

  /**
   * Returns true if this element belongs to @p registry without accessing any registry tables.
   *
   * This is an advanced/internal ECS escape hatch for checking document ownership without
   * dereferencing the registry. Always returns false when @p registry is null.
   *
   * @param registry Registry pointer to compare against this element's owning document.
   */
  bool belongsToRegistry(const Registry* registry) const {
    return registry != nullptr && handle_.unsafeRegistry() == registry;
  }

  /**
   * Get the underlying \ref donner::EntityHandle.
   *
   * This is an unsafe advanced escape hatch. In
   * \ref donner::svg::ThreadingMode::ConcurrentDom, callers must hold an explicit document access
   * guard while reading or mutating the returned handle.
   */
  EntityHandle unsafeEntityHandle() const { return handle_.unsafeResolve(); }

  /// Get the underlying \ref donner::EntityHandle, for advanced use-cases that require direct
  /// access to the ECS.
  EntityHandle entityHandle() const {
    handle_.assertScopedEntityHandleAccessAllowed();
    return unsafeEntityHandle();
  }

  /**
   * Run a callback with scoped read access to this element's document and resolved entity handle.
   *
   * In \ref donner::svg::ThreadingMode::ConcurrentDom, use this to batch repeated reads such as
   * sibling traversal or descendant scans under one document read lock.
   *
   * @param callback Callable invoked as `callback(DocumentReadAccess&, EntityHandle)`.
   */
  template <typename Callback>
  decltype(auto) withReadAccess(Callback&& callback) const {
    DocumentReadAccess access = handle_.readAccess();
    EntityHandle handle = handle_.resolve();
    using Result = std::invoke_result_t<Callback, DocumentReadAccess&, EntityHandle>;
    if constexpr (std::is_void_v<Result>) {
      std::forward<Callback>(callback)(access, handle);
    } else {
      return std::forward<Callback>(callback)(access, handle);
    }
  }

  /**
   * Run a callback with scoped write access to this element's document and resolved entity handle.
   *
   * Nested DOM setters called by the callback reuse this write access and coalesce their mutation
   * revision bumps. Raw ECS mutations made through the handle should call
   * `DocumentWriteAccess::bumpMutationRevision()`.
   *
   * @param callback Callable invoked as `callback(DocumentWriteAccess&, EntityHandle)`.
   */
  template <typename Callback>
  decltype(auto) withWriteAccess(Callback&& callback) const {
    DocumentMutationBatch batch = handle_.mutationBatch(false);
    EntityHandle handle = handle_.resolve();
    using Result = std::invoke_result_t<Callback, DocumentWriteAccess&, EntityHandle>;
    if constexpr (std::is_void_v<Result>) {
      std::forward<Callback>(callback)(batch.access(), handle);
    } else {
      return std::forward<Callback>(callback)(batch.access(), handle);
    }
  }

  /// Get the element id, the value of the "id" attribute.
  RcString id() const;

  /**
   * Set the element id, the value of the "id" attribute.
   *
   * @param id New id to set.
   */
  void setId(std::string_view id);

  /// Get the element class name, the value of the "class" attribute.
  RcString className() const;

  /**
   * Set the element class name, the value of the "class" attribute.
   *
   * @param name New class name to set.
   */
  void setClassName(std::string_view name);

  /**
   * Get the class names in the "class" attribute, matching the DOM `classList`: the names between
   * whitespace, in order and without duplicates. This is a copy that later changes do not affect.
   *
   * A value that alone exceeds the document's limit for parsed values, \ref
   * parser::SVGParser::Options::maximumParsedPayloadSize, is not split, because the list would take
   * many times the memory of the text. By default that is about 1 MiB of text. \ref getAttribute
   * still returns the text.
   *
   * @return The class names, empty if there is no "class" attribute. `OperationError` if the value
   *   exceeds the document's limit, never a shortened list.
   */
  [[nodiscard]] Expected<std::vector<RcString>, DomError> classList() const;

  /**
   * Returns true if the "class" attribute contains a class name. Names are case-sensitive.
   * Scans token-by-token without building a list, so it also handles values over the limit for
   * parsed values.
   *
   * @param name Class name to look for.
   */
  bool hasClass(std::string_view name) const;

  /**
   * Add a class name to the "class" attribute, after the existing ones. As in the DOM, this writes
   * the attribute as \ref classList joined with single spaces.
   *
   * @param name Class name to add.
   * @return `SyntaxError` if \p name is empty, `InvalidCharacterError` if it contains whitespace,
   *   `OperationError` if the existing or resulting value exceeds the document's limit (see \ref
   *   classList), or an error from \ref setAttribute. After an error, nothing is changed.
   */
  Expected<void, DomError> addClass(std::string_view name);

  /**
   * Remove a class name from the "class" attribute. As in the DOM, this writes the attribute as
   * \ref classList joined with single spaces, and removing the last name leaves an empty attribute.
   *
   * @param name Class name to remove. It is not an error if the element does not have it.
   * @return The same errors as \ref addClass, including `OperationError` if the existing or
   *   resulting value exceeds the document's limit (see \ref classList).
   */
  Expected<void, DomError> removeClass(std::string_view name);

  /**
   * Add a class name if the element does not have it, or remove it if it does.
   *
   * @param name Class name to toggle.
   * @param force If set, only add the name (true) or only remove it (false).
   * @return Whether the element has the class afterwards, or the same errors as \ref addClass,
   *   including `OperationError` if the existing or resulting value exceeds the document's limit
   *   (see \ref classList).
   */
  Expected<bool, DomError> toggleClass(std::string_view name,
                                       std::optional<bool> force = std::nullopt);

  /**
   * Set the element style, the value of the "style" attribute.
   *
   * @param style New style to set.
   */
  void setStyle(std::string_view style);

  /**
   * Update the element style, adding new properties or overriding existing ones (without removing
   * them).
   *
   * @param style Style updates to apply, as a CSS style string (e.g. "fill:red;").
   */
  void updateStyle(std::string_view style);

  /**
   * Set the value of a presentation attribute, such as "fill" or "stroke". Note that this accepts
   * the CSS value, not the XML attribute value.
   *
   * `gradientTransform` on gradient elements and `patternTransform` on `<pattern>` are accepted
   * under their XML names and applied as the `transform` property.
   *
   * @param name Name of the attribute to set.
   * @param value New value to set.
   * @return true if the attribute was set, false if the attribute is not a valid presentation
   * attribute for this element, or a \ref ParseDiagnostic if the value is invalid.
   */
  ParseResult<bool> trySetPresentationAttribute(std::string_view name, std::string_view value);

  /**
   * Returns true if the element has an attribute with the given name.
   *
   * @param name Name of the attribute to check.
   * @return true if the attribute exists, false otherwise.
   */
  bool hasAttribute(const xml::XMLQualifiedNameRef& name) const;

  /**
   * Get the value of an attribute, if it exists.
   *
   * @param name Name of the attribute to get.
   * @return The value of the attribute, or \c std::nullopt if the attribute does not exist.
   */
  std::optional<RcString> getAttribute(const xml::XMLQualifiedNameRef& name) const;

  /**
   * Find attributes matching the given name matcher.
   *
   * @param matcher Matcher to use to find attributes. If
   * \ref donner::xml::XMLQualifiedNameRef::namespacePrefix is `*`, the matcher will match any
   * namespace with the given attribute name.
   * @return A vector of attributes matching the given name matcher.
   */
  SmallVector<xml::XMLQualifiedNameRef, 1> findMatchingAttributes(
      const xml::XMLQualifiedNameRef& matcher) const;

  /**
   * Get the list of attributes for this element.
   *
   * @return The qualified names of attributes present on this element.
   */
  SmallVector<xml::XMLQualifiedNameRef, 10> attributes() const;

  /**
   * Set the value of a generic XML attribute, which may be either a presentation attribute or
   * custom user-provided attribute.
   *
   * This API supports a superset of \ref trySetPresentationAttribute, however its parse errors are
   * ignored. If the attribute is not a presentation attribute, or there are parse errors the
   * attribute will be stored as a custom attribute instead.
   *
   * @param name Name of the attribute to set.
   * @param value New value to set.
   * @return `InvalidCharacterError` if \p name cannot be written as an attribute name in XML, such
   *   as `""`, `"a b"` or `"1a"`. The DOM accepts some of these names, such as `"1a"`.
   *   `OperationError` if the element is in the source text of the document and the source cannot
   *   be updated, for example because \p value contains a control character. The DOM has no such
   *   limit. After an error, the element and the source are unchanged.
   */
  Expected<void, DomError> setAttribute(const xml::XMLQualifiedNameRef& name,
                                        std::string_view value);

  /**
   * Remove an attribute, which may be either a presentation attribute or custom user-provided
   * attribute.
   *
   * If this is a presentation attribute, the presentation attribute's value will be removed
   * (internally by setting the value to 'initial').
   *
   * @param name Name of the attribute to remove.
   */
  void removeAttribute(const xml::XMLQualifiedNameRef& name);

  /**
   * Get an owning reference to the \ref SVGDocument containing this element.
   */
  SVGDocument ownerDocument();

  /**
   * Get this element's parent, if it exists.
   *
   * @return The parent element, or \c std::nullopt if this is the root element or the element has
   * not been inserted into a document tree.
   */
  std::optional<SVGElement> parentElement() const;

  /**
   * Get the first child of this element, if it exists.
   *
   * @return The first child element, or \c std::nullopt if the element has no children.
   */
  std::optional<SVGElement> firstChild() const;

  /// Selector navigation charging skipped non-element nodes. @param budget Shared work budget.
  std::optional<SVGElement> firstChild(css::SelectorTraversalBudget* budget) const;

  /**
   * Whether this element is empty under the CSS :empty content rules.
   * Comments and processing instructions do not count; document whitespace is ignored.
   * @param budget Optional shared node-visit budget; exhaustion returns false.
   * @return True when no element or non-whitespace text children exist.
   */
  bool isEmptyForSelector(css::SelectorTraversalBudget* budget = nullptr) const;

  /**
   * Get the last child of this element, if it exists.
   *
   * @return The last child element, or \c std::nullopt if the element has no children.
   */
  std::optional<SVGElement> lastChild() const;

  /// Selector navigation charging skipped non-element nodes. @param budget Shared work budget.
  std::optional<SVGElement> lastChild(css::SelectorTraversalBudget* budget) const;

  /**
   * Get the previous sibling of this element, if it exists.
   *
   * @return The previous sibling element, or \c std::nullopt if the element has no previous
   * sibling.
   */
  std::optional<SVGElement> previousSibling() const;

  /// Selector navigation charging skipped non-element nodes. @param budget Shared work budget.
  std::optional<SVGElement> previousSibling(css::SelectorTraversalBudget* budget) const;

  /**
   * Get the next sibling of this element, if it exists.
   *
   * For tight traversal loops in \ref donner::svg::ThreadingMode::ConcurrentDom, wrap the loop in
   * \ref withReadAccess so each step can reuse the same read access.
   *
   * @return The next sibling element, or \c std::nullopt if the element has no next sibling.
   */
  std::optional<SVGElement> nextSibling() const;

  /// Selector navigation charging skipped non-element nodes. @param budget Shared work budget.
  std::optional<SVGElement> nextSibling(css::SelectorTraversalBudget* budget) const;

  /**
   * Get the nearest ancestor \ref xml_svg element, matching the SVG DOM `ownerSVGElement`
   * attribute. Cast the result with `cast<SVGSVGElement>()` to use its accessors.
   *
   * @return The nearest ancestor \ref xml_svg, or \c std::nullopt for the outermost \ref xml_svg
   * and for elements without an \ref xml_svg ancestor.
   */
  std::optional<SVGElement> ownerSVGElement() const;

  /**
   * Get the nearest ancestor element that establishes an SVG viewport, matching the SVG DOM
   * `viewportElement` attribute: an \ref xml_svg or \ref xml_symbol ancestor. \ref
   * SVGGraphicsElement::getCTM maps into the coordinate system the returned element is placed in.
   *
   * @return The nearest viewport-establishing ancestor, or \c std::nullopt for the outermost
   * \ref xml_svg and for elements without such an ancestor.
   */
  std::optional<SVGElement> viewportElement() const;

  /**
   * Copy this element, matching the DOM `cloneNode`. The copy belongs to the same document and has
   * no parent, so it is not rendered until it is inserted.
   *
   * The copy has the same attributes, including `id`, which the caller usually changes to keep ids
   * unique. A value that was set through a typed setter, such as
   * \ref donner::svg::SVGRectElement::setWidth, is copied too. If the attribute of such a value
   * still has the old value, that is also true for the copy. Inserting a copied
   * \ref xml_line below an element that is in the source sets its coordinates from the attributes
   * again.
   *
   * An element that is being animated is copied with its values from before the animation. Begin
   * and end times that were added through calls such as
   * \ref donner::svg::SVGAnimationElement::beginElement are not copied, and neither is a frame that
   * is bound with \ref donner::svg::SVGForeignObjectElement::setRenderTarget.
   *
   * Inserting the copy below an element that is in the source writes its tag names as they are, so
   * their prefixes must be declared at that place. A stylesheet that would exceed the resource
   * limits of the document is copied without its text.
   *
   * Comments and processing instructions are not copied. The text of elements that never render it,
   * such as \ref xml_g, is copied and written when the copy is inserted below an element that is in
   * the source. An XML element that has no \ref SVGElement, for example one that was added through
   * \ref donner::xml::XMLNode to an element outside the document, is not copied.
   *
   * @param deep If true, copy the text and all descendants too. If false, the copy has no children
   * and no text.
   * @return The copy.
   */
  SVGElement cloneNode(bool deep = false) const;

  /**
   * Insert \p newNode as a child, before \p referenceNode. If \p referenceNode is std::nullopt,
   * append the child.
   *
   * If \p newNode is already in the tree, it is first removed from its parent before reinsertion.
   *
   * @pre \p newNode must not be an ancestor of this element (inserting a parent as a child of its
   * descendant would create a cycle, which is undefined behavior).
   *
   * @param newNode New node to insert.
   * @param referenceNode A child of this node to insert \p newNode before, or \c std::nullopt.
   * @return Success, or a \ref DomError (\ref DomErrorType::WrongDocumentError,
   * \ref DomErrorType::HierarchyRequestError, \ref DomErrorType::NotFoundError, or
   * \ref DomErrorType::OperationError) leaving the tree and source unchanged.
   */
  Expected<void, DomError> insertBefore(const SVGElement& newNode,
                                        std::optional<SVGElement> referenceNode);

  /**
   * Append \p child as a child of the current node.
   *
   * If child is already in the tree, it is first removed from its parent before reinsertion.
   *
   * @param child Node to append.
   * @return Success, or a \ref DomError leaving the tree and source unchanged.
   */
  Expected<void, DomError> appendChild(const SVGElement& child);

  /**
   * Replace \p oldChild with \p newChild in the tree, removing \p oldChild and inserting \p
   * newChild in its place.
   *
   * If \p newChild is already in the tree, it is first removed from its parent before reinsertion.
   *
   * @param newChild New child to insert.
   * @param oldChild Old child to remove, must be a child of the current node.
   * @return Success, or a \ref DomError leaving the tree and source unchanged.
   */
  Expected<void, DomError> replaceChild(const SVGElement& newChild, const SVGElement& oldChild);

  /**
   * Remove \p child from this node.
   *
   * @param child Child to remove, must be a child of the current node.
   * @return Success, or a \ref DomError leaving the tree and source unchanged.
   */
  Expected<void, DomError> removeChild(const SVGElement& child);

  /**
   * Remove this node from its parent, if it has one. Has no effect if this has no parent or is the
   * document's root \ref SVGDocument::svgElement.
   */
  void remove();

  /**
   * Get the text of this element and all its descendants in document order, as the DOM's
   * `textContent` does. CDATA sections count, comments and processing instructions do not.
   *
   * Text directly inside elements that do not use it, such as `<g>`, `<svg>`, unknown elements or a
   * `<style>` that is not CSS, is not included. This also applies to the white space between child
   * elements there.
   */
  RcString textContent() const;

  /**
   * Replace all children of this element with \p text, as the DOM's `textContent` does. This
   * removes child elements, comments, processing instructions and CDATA sections. Removed elements
   * that have a handle stay valid, as after \ref removeChild. An empty \p text leaves no children.
   *
   * If this element is in the source text of the document, the source is updated too. Nothing
   * changes if \p text is already the only content of this element.
   *
   * The text cannot be set in these cases. The DOM accepts the text in the first two:
   * - \p text is not empty, and this element is not a `<text>`, `<tspan>`, `<textPath>`, `<a>`,
   *   `<title>`, `<desc>`, `<metadata>` or CSS `<style>` element.
   * - The source is updated, and \p text has characters that XML cannot hold, such as U+0000.
   * - \p text exceeds a limit of the document.
   *
   * @param text New text, not escaped.
   * @return `OperationError` if the text cannot be set. The element, its children and the source
   * are then unchanged.
   */
  Expected<void, DomError> setTextContent(std::string_view text);

  /**
   * Returns true if the two SVGElement handles reference the same underlying element.
   */
  bool operator==(const SVGElement& other) const { return handle_ == other.handle_; }

  /**
   * Returns true if the two SVGElement handles reference different underlying elements.
   */
  bool operator!=(const SVGElement& other) const { return handle_ != other.handle_; }

  /**
   * Return true if this element "is a" instance of type, i.e. if it can be cast to a specific type
   * with \ref cast.
   *
   * @tparam Derived Type to check.
   */
  template <typename Derived>
  bool isa() const {
    if constexpr (std::is_same_v<Derived, SVGElement>) {
      return true;
    } else if constexpr (requires { Derived::Type; }) {
      static_assert(std::is_same_v<std::remove_cvref_t<decltype(Derived::Type)>, ElementType>,
                    "Derived::Type must be an ElementType");
      return Derived::Type == type();

      // If there is a Derived::IsBaseOf(ElementType) method, we're casting to a base class. Call it
      // to ensure we can.
    } else if constexpr (requires { Derived::IsBaseOf(ElementType{}); }) {
      return Derived::IsBaseOf(type());
    } else {
      static_assert(false, "isa<>() called on a type that is not a valid SVGElement");
    }
  }

  /**
   * Cast this element to its derived type.
   *
   * @pre Requires this element to be of type \p Derived::Type.
   * @return A reference to this element, cast to the derived type.
   */
  template <typename Derived>
  Derived cast() {
    UTILS_RELEASE_ASSERT(isa<Derived>());
    // Derived must inherit from SVGElement, and have no additional members.
    static_assert(std::is_base_of_v<SVGElement, Derived>);
    static_assert(sizeof(SVGElement) == sizeof(Derived));
    return *reinterpret_cast<Derived*>(this);  // NOLINT: Reinterpret cast validated by assert.
  }

  /**
   * Cast this element to its derived type (const version).
   *
   * @pre Requires this element to be of type \p Derived::Type.
   * @return A reference to this element, cast to the derived type.
   */
  template <typename Derived>
  Derived cast() const {
    UTILS_RELEASE_ASSERT(isa<Derived>());
    // Derived must inherit from SVGElement, and have no additional members.
    static_assert(std::is_base_of_v<SVGElement, Derived>);
    static_assert(sizeof(SVGElement) == sizeof(Derived));
    // NOLINTNEXTLINE: Reinterpret cast validated by assert.
    return *reinterpret_cast<const Derived*>(this);
  }

  /**
   * Cast this element to its derived type, if possible. Return \c std::nullopt otherwise.
   *
   * @return A reference to this element, cast to the derived type, or \c std::nullopt if the
   * element is not of the correct type.
   */
  template <typename Derived>
  std::optional<Derived> tryCast() {
    if (isa<Derived>()) {
      return cast<Derived>();
    }

    return std::nullopt;
  }

  /**
   * Cast this element to its derived type, if possible. Return \c std::nullopt otherwise (const
   * version).
   *
   * @return A reference to this element, cast to the derived type, or \c std::nullopt if the
   * element is not of the correct type.
   */
  template <typename Derived>
  std::optional<const Derived> tryCast() const {
    if (isa<Derived>()) {
      return cast<Derived>();
    }

    return std::nullopt;
  }

  /**
   * Find the first descendant of this element, in document order, that matches the given CSS
   * selector. This element itself is not matched.
   *
   * This method performs its own scoped read. For repeated DOM reads in
   * \ref donner::svg::ThreadingMode::ConcurrentDom, wrap the surrounding scan in
   * \ref withReadAccess so nested reads reuse the same document access.
   *
   * ```
   * auto element = document.svgElement().querySelector("#elementId");
   * ```
   *
   * To find things relative to the current element, use `:scope`:
   * ```
   * auto rectInElement = element.querySelector(":scope > rect");
   * ```
   *
   * @param selector CSS selector to match. If the selector string is invalid, returns
   * \c std::nullopt; use \ref tryQuerySelector to get the error.
   * @return The first matching element, or `std::nullopt` if no element matches.
   */
  std::optional<SVGElement> querySelector(std::string_view selector);

  /**
   * Like \ref querySelector, but reports an invalid selector as an error, as the DOM does.
   *
   * @param selector CSS selector to match.
   * @return The first matching element or `std::nullopt`, `SyntaxError` if the selector is
   *   invalid, or `OperationError` if the search exceeds the selector work budget.
   */
  Expected<std::optional<SVGElement>, DomError> tryQuerySelector(std::string_view selector);

  /**
   * Find every descendant of this element that matches the given CSS selector, in document
   * order. This element itself is not matched. Elements inside `<use>` shadow trees are not
   * descendants and are never returned; authored children of a `<use>` element are.
   *
   * Selectors are matched against the whole document, so `"g rect"` also matches a `rect`
   * whose `g` ancestor is outside this subtree. Use `:scope` to anchor the selector to this
   * element:
   * ```
   * std::vector<SVGElement> directRects = element.querySelectorAll(":scope > rect");
   * ```
   *
   * This method performs its own scoped read, like \ref querySelector.
   *
   * @param selector CSS selector to match. If the selector string is invalid, returns an empty
   * vector (no error is reported), matching \ref querySelector.
   * @return The matching elements in document order, or an empty vector if none match. Also
   * empty if the search exceeds the selector work budget. Use \ref tryQuerySelectorAll to get the
   * error.
   */
  std::vector<SVGElement> querySelectorAll(std::string_view selector);

  /**
   * Like \ref querySelectorAll, but reports an invalid selector as an error, as the DOM does.
   *
   * @param selector CSS selector to match.
   * @return The matching elements in document order, `SyntaxError` if the selector is
   *   invalid, or `OperationError` if the search exceeds the selector work budget.
   */
  Expected<std::vector<SVGElement>, DomError> tryQuerySelectorAll(std::string_view selector);

  /**
   * Returns true if this element matches the given CSS selector. Inside \p selector, `:scope`
   * matches this element.
   *
   * ```
   * if (element.matches("g.layer > rect")) { ... }
   * ```
   *
   * @param selector CSS selector to match. An invalid selector string matches nothing and returns
   * false; use \ref tryMatches to get the error.
   */
  bool matches(std::string_view selector) const;

  /**
   * Like \ref matches, but reports an invalid selector as an error, as the DOM does.
   *
   * @param selector CSS selector to match.
   * @return Whether this element matches, `SyntaxError` if the selector is
   *   invalid, or `OperationError` if the search exceeds the selector work budget.
   */
  Expected<bool, DomError> tryMatches(std::string_view selector) const;

  /**
   * Find the nearest inclusive ancestor of this element that matches the given CSS selector:
   * this element first, then its parent, and so on up to the root `<svg>` element. Inside
   * \p selector, `:scope` matches this element.
   *
   * ```
   * std::optional<SVGElement> layer = element.closest("g.layer");
   * ```
   *
   * @param selector CSS selector to match. An invalid selector string returns `std::nullopt`; use
   * \ref tryClosest to get the error.
   * @return The closest matching element, which may be this element, or `std::nullopt` if no
   * inclusive ancestor matches.
   */
  std::optional<SVGElement> closest(std::string_view selector) const;

  /**
   * Like \ref closest, but reports an invalid selector as an error, as the DOM does.
   *
   * @param selector CSS selector to match.
   * @return The closest matching element or `std::nullopt`, `SyntaxError` if the selector is
   *   invalid, or `OperationError` if the search exceeds the selector work budget.
   */
  Expected<std::optional<SVGElement>, DomError> tryClosest(std::string_view selector) const;

  /**
   * Get the computed CSS style of this element, after the CSS cascade has been applied. The
   * returned \ref donner::svg::PropertyRegistry contains resolved values for all CSS properties
   * (fill, stroke, font-size, etc.).
   *
   * The reference is valid until the element's style is invalidated or recomputed, or until the
   * element or its document is destroyed. Copy any property values you need to keep across those
   * operations.
   *
   * @note Include `donner/svg/properties/PropertyRegistry.h` to inspect the returned properties.
   */
  const PropertyRegistry& getComputedStyle() const;

  /**
   * The element's own specified style properties - the parsed `style` attribute plus presentation
   * attributes, before the CSS cascade and inheritance - or `nullptr` when the element carries no
   * style data.
   *
   * Unlike \ref getComputedStyle this never computes anything, making it suitable for diagnostics
   * that must observe style state without mutating it.
   *
   * @note Include `donner/svg/properties/PropertyRegistry.h` to inspect the returned properties.
   */
  const PropertyRegistry* specifiedStyle() const;

  /**
   * The cascaded computed style if it has already been computed (by rendering or a prior
   * \ref getComputedStyle call), otherwise `nullptr`.
   *
   * Unlike \ref getComputedStyle this never triggers style computation, making it suitable for
   * diagnostics that must observe whether - and with which values - the style cascade has run.
   *
   * @note Include `donner/svg/properties/PropertyRegistry.h` to inspect the returned properties.
   */
  const PropertyRegistry* computedStyleIfPresent() const;

  /**
   * The renderer-resolved fill paint from this element's prepared rendering instance, or
   * `std::nullopt` when the render tree has not been built or this element has no rendering
   * instance.
   *
   * Resolved paint-server references are reported as
   * \ref donner::svg::PaintServer::ElementReference carrying the \ref Reference::UrlForId of
   * the referenced element (empty href if the target has no id) and the resolved fallback color.
   * Never computes anything; diagnostics-safe.
   */
  std::optional<PaintServer> resolvedFillPaint() const;

protected:
  /**
   * Restore a document that external `<use>` elements drew to its own styles and prepare it again,
   * so a read of computed or derived state does not observe a host occurrence. Call under write
   * access.
   */
  void restoreStandaloneState() const;

  /**
   * Scoped mutation helper that runs cleanup before committing the mutation revision.
   *
   * This is intended for element setters that need to invalidate cached computed state after the
   * raw SVG attribute component is changed. The callback runs while the write access from the
   * mutation batch is still active, and before the coalesced mutation revision is committed.
   */
  template <typename InvalidateCallback>
  class ScopedMutation {
  public:
    /**
     * Begin a mutation batch and retain the cleanup callback for scope exit.
     *
     * @param handle Element anchor whose document owns the mutation batch.
     * @param invalidateOnScopeExit Cleanup invoked before the batch commits its revision.
     */
    ScopedMutation(const ElementAnchor& handle, InvalidateCallback invalidateOnScopeExit)
        : mutation_(handle.mutationBatch()),
          invalidateOnScopeExit_(std::move(invalidateOnScopeExit)) {}

    ScopedMutation(const ScopedMutation& other) = delete;
    ScopedMutation(ScopedMutation&& other) = delete;
    ScopedMutation& operator=(const ScopedMutation& other) = delete;
    ScopedMutation& operator=(ScopedMutation&& other) = delete;

    ~ScopedMutation() { invalidateOnScopeExit_(); }

    /// Get the active write access for this mutation.
    DocumentWriteAccess& access() { return mutation_.access(); }

  private:
    DocumentMutationBatch mutation_;
    InvalidateCallback invalidateOnScopeExit_;
  };

  /**
   * Create a scoped mutation that runs \p invalidateOnScopeExit before the revision commit.
   *
   * @param invalidateOnScopeExit Callable invoked while write access is still held.
   */
  template <typename InvalidateCallback>
  ScopedMutation<std::decay_t<InvalidateCallback>> mutationScope(
      InvalidateCallback&& invalidateOnScopeExit) const {
    return ScopedMutation<std::decay_t<InvalidateCallback>>(
        handle_, std::forward<InvalidateCallback>(invalidateOnScopeExit));
  }

  /**
   * Set an attribute from an XML mutation and return any SVG semantic parse diagnostic.
   *
   * A presentation attribute value that does not parse is stored as authored and takes part in the
   * cascade as the property's initial value, both when a document is parsed and when an attribute
   * is edited. The parse error is still returned. See
   * https://www.w3.org/TR/2026/CR-SVG2-20261006/types.html#syntax.
   *
   * @param name Name of the attribute to set.
   * @param value New value to set.
   * @param[out] consumedAsPresentationAttribute When non-null, set to true if the value was
   *   recognized and applied as a presentation attribute, and false if it did not parse or was
   *   stored only as a generic XML attribute, in which case the caller re-derives any state that
   *   only the attribute parser sets. Lets a caller that needs to know the outcome avoid repeating
   *   the presentation-attribute parse to find out.
   */
  std::optional<ParseDiagnostic> setAttributeFromXMLMutation(
      const xml::XMLQualifiedNameRef& name, std::string_view value,
      bool* consumedAsPresentationAttribute = nullptr, bool markSettledTransformPaint = true);

  /**
   * Remove an attribute from an XML mutation without writing back to XML source.
   *
   * @param name Name of the attribute to remove.
   */
  void removeAttributeFromXMLMutation(const xml::XMLQualifiedNameRef& name);

  /**
   * Get the functions of the attribute that maps to the `transform` property. A matrix set through
   * a typed setter replaces the attribute, so it is returned as a single `matrix()` function.
   *
   * @param name Attribute name: `transform`, `gradientTransform` or `patternTransform`.
   * @return The functions in authored order, empty if the attribute is absent, empty or invalid.
   */
  std::vector<TransformFunction> transformListAttribute(std::string_view name) const;

  /**
   * Set the attribute that maps to the `transform` property, replacing its previous value and any
   * matrix set through a typed setter.
   *
   * @param name Attribute name: `transform`, `gradientTransform` or `patternTransform`.
   * @param functions Functions in authored order.
   * @return False, leaving the element unchanged, if an argument or the combined matrix is not
   *   finite.
   */
  bool setTransformListAttribute(std::string_view name,
                                 const std::vector<TransformFunction>& functions);

private:
  using PresentationAttributeStore = void (*)(const ElementAnchor&, DocumentWriteAccess&,
                                              std::string_view, std::string_view);
  /// Which value a presentation attribute contributes to the cascade.
  enum class PresentationValue {
    Authored,  //!< The attribute's text, which is rejected when it does not parse.
    Initial,   //!< The property's initial value, whatever the text is.
  };
  template <bool kLiveStyle>
  void setIdImpl(std::string_view id);
  template <bool kLiveStyle>
  void setClassNameImpl(std::string_view name);
  template <bool kLiveStyle>
  void setStyleImpl(std::string_view style);
  template <bool kLiveStyle>
  ParseResult<bool> trySetPresentationAttributeImpl(
      std::string_view name, std::string_view value,
      PresentationAttributeStore syncSource = nullptr,
      PresentationValue applied = PresentationValue::Authored,
      bool markSettledTransformPaint = true);
  /// Stores \p value, which did not parse, and applies the property's initial value for it.
  template <bool kLiveStyle>
  void setInvalidPresentationAttributeImpl(std::string_view name, std::string_view value);
  template <bool kLiveStyle>
  std::optional<ParseDiagnostic> setAttributeImpl(const xml::XMLQualifiedNameRef& name,
                                                  std::string_view value, bool* consumed,
                                                  bool markSettledTransformPaint = true);
  template <bool kLiveStyle>
  void removeAttributeImpl(const xml::XMLQualifiedNameRef& name);

protected:
  /**
   * Set or clear an element's `href` reference attribute. Clearing removes both `href` and
   * `xlink:href` in a single mutation batch so an XLink fallback cannot remain active.
   *
   * @param value New target IRI, or `std::nullopt` to clear both reference attributes.
   */
  void setHrefAttribute(std::optional<std::string_view> value);

  /**
   * Set an attribute without forcing a settled-transform paint invalidation, preserving retained
   * move updates for typed transform setters.
   *
   * @param name Attribute name to set.
   * @param value Raw unescaped attribute value.
   */
  void setAttributeWithoutSettledTransformPaint(const xml::XMLQualifiedNameRef& name,
                                                std::string_view value);

  /**
   * Acquire write access for creating an element in a document.
   *
   * @param document Containing document.
   */
  static DocumentWriteAccess CreateElementWriteAccess(SVGDocument& document);

  /**
   * Acquire a mutation scope for creating an element in a document.
   *
   * @param document Containing document.
   */
  static DocumentMutationBatch CreateElementMutationBatch(SVGDocument& document);

  /**
   * Create a new Entity within the document ECS, and return a handle to it.
   *
   * @param document Containing document.
   */
  static EntityHandle CreateEmptyEntity(SVGDocument& document);

  /**
   * Create a new Entity within a guarded document ECS, and return a handle to it.
   *
   * @param access Active write access for the containing document.
   */
  static EntityHandle CreateEmptyEntity(DocumentWriteAccess& access);

  /**
   * Create a new SVG element instance on a given \ref donner::Entity.
   *
   * @param handle Entity to create the element on.
   * @param tagName XML element type, e.g. "svg" or "rect", with an optional namespace.
   * @param Type Type of the entity.
   */
  static void CreateEntityOn(EntityHandle handle, const xml::XMLQualifiedNameRef& tagName,
                             ElementType Type);

  /// Get the underlying ECS Registry, which holds all data for the document, for advanced use.
  Registry& unsafeRegistry() const { return *handle_.unsafeRegistry(); }

  /// Get the underlying ECS Registry, which holds all data for the document, for advanced use.
  Registry& registry() const { return *handle_.registry(); }

  /**
   * Convert an Entity to an EntityHandle, for advanced use.
   *
   * @param entity Entity to convert.
   */
  EntityHandle toHandle(Entity entity) const { return EntityHandle(registry(), entity); }

  /// The lifetime-aware ECS entity anchor for this element.
  ElementAnchor handle_;
};

}  // namespace donner::svg
