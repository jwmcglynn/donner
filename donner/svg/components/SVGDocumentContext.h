#pragma once
/// @file

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string_view>
#include <vector>

#include "donner/base/EcsRegistry.h"
#include "donner/base/ParseDiagnostic.h"
#include "donner/base/RcString.h"
#include "donner/base/Utils.h"
#include "donner/base/Vector2.h"
#include "donner/base/xml/XMLQualifiedName.h"
#include "donner/css/MediaEnvironment.h"
#include "donner/svg/SVGDocumentHandle.h"
#include "donner/svg/components/IdComponent.h"
#include "donner/svg/components/NodeLifetimeComponent.h"

namespace donner::svg {

// Forward declarations
class ElementAnchor;
class SVGDocument;
class SVGElement;

}  // namespace donner::svg

namespace donner::xml {

// Forward declaration
class XMLNode;

}  // namespace donner::xml

/**
 * Contains the implementation of the Donner ECS, \see \ref EcsArchitecture.
 *
 * Classes are named as follows:
 * - `*System` - Stateless object that accesses and manipulates components.
 * - `*Component` - Data storage struct with minimal logic, which may be attached to an \ref Entity.
 * - `Computed*Component` - Created when processing the tree and preparing it for rendering, stores
 * intermediate object state derived from regular components. Is used to apply the CSS cascade and
 * to cache shape path data.
 * - `*Context` - Contains global state of an SVG document, which are stored in the \c
 * Registry::ctx().
 * - `*Tag` - Used to tag an entity with a specific purpose, like to disable rendering behavior
 * (like inheritance with \ref DoNotInheritFillOrStrokeTag).
 */
namespace donner::svg::components {

class TreeMutation;

/// Result of \ref SVGDocumentContext::reapplyTypedAttribute.
struct TypedAttributeEdit {
  /// Whether the edited attribute is one of the element's type-specific attributes.
  bool typed = false;
  /// The edited attribute's parse error or warning, if its value did not parse.
  std::optional<ParseDiagnostic> diagnostic;
};

/**
 * Holds global state of an SVG document, such as the root element, id-to-element mapping, and the
 * document size.
 *
 * One instance of this class is created per SVG document.
 *
 * Access the document context via the \c Registry::ctx API:
 * ```
 * SVGDocumentContext& context = registry.ctx().get<SVGDocumentContext>();
 * Entity foo = context.getEntityById("foo");
 * ```
 */
class SVGDocumentContext {
private:
  friend class ::donner::svg::ElementAnchor;
  friend class ::donner::svg::SVGDocument;
  friend class ::donner::svg::SVGElement;

  /// Tag to allow internal construction, used by \ref SVGDocument.
  struct InternalCtorTag {};

public:
  /**
   * Internal constructor, creates a context on the given \ref SVGDocument.
   *
   * To use this class, access it via the \c Registry::ctx API.
   * ```
   * SVGDocumentContext& context = registry.ctx().get<SVGDocumentContext>();
   * ```
   *
   * @param ctorTag Internal tag to allow construction.
   * @param documentState Shared state for the document.
   */
  explicit SVGDocumentContext(InternalCtorTag ctorTag, SVGDocumentHandle documentState);

  /// Current canvas size, if set. Equivalent to the window size, which controls how the SVG
  /// contents are rendered.
  std::optional<Vector2i> canvasSize;

  /// Host settings that CSS media queries are evaluated against. Configure via \ref
  /// SVGDocument::setMediaSettings.
  css::MediaSettings mediaSettings;

  /// Viewport size in CSS pixels that CSS media queries are evaluated against, for a document that
  /// is drawn inside another one. When unset, they use \ref canvasSize.
  std::optional<Vector2d> mediaViewport;

  /// Zoom factor of the document, from \ref SVGSVGElement::setCurrentScale on the outermost `svg`.
  double currentScale = 1.0;

  /// Pan offset of the document in canvas coordinates, applied after \ref currentScale. From \ref
  /// SVGSVGElement::setCurrentTranslate on the outermost `svg`.
  Vector2d currentTranslate;

  /// Returns true if \ref currentScale and \ref currentTranslate change anything. This is exact,
  /// unlike the comparison operator of `Vector2d`.
  bool hasZoomOrPan() const {
    return currentScale != 1.0 || currentTranslate.x != 0.0 || currentTranslate.y != 0.0;
  }

  /// Current document time in seconds, advanced by \ref SVGDocument::setTime(). Used by the
  /// animation system to evaluate animation state.
  double documentTime = 0.0;

  /// User's preferred languages, in priority order, used to evaluate the `systemLanguage`
  /// conditional processing attribute (see \ref
  /// donner::svg::components::ConditionalProcessingComponent and \ref xml_switch). Defaults to
  /// `{"en"}`. Configure via \ref SVGDocument::setUserLanguages.
  std::vector<RcString> userLanguages = {RcString("en")};

  /// Extension IRIs the host declared for the `requiredExtensions` conditional processing
  /// attribute, sorted and without duplicates. Empty by default: Donner declares no extension on
  /// the host's behalf. Configure via \ref SVGDocument::setSupportedExtensions.
  std::vector<RcString> supportedExtensions;

  /// Root entity of the document, which contains the \ref xml_svg element.
  Entity rootEntity = entt::null;

  /// ID of the \ref xml_view element whose attributes replace those of the root `<svg>`, or empty
  /// for the document's own view. Configure via \ref SVGDocument::setCurrentView.
  RcString currentViewId;

  /// Maximum direct content chunks projected by later incremental source edits.
  std::size_t maximumContentProjectionChunks = 4096;

  /// Whether the parse that built this document created experimental element types. Incremental
  /// source edits build the same element types as that parse.
  bool experimentalElementsEnabled = false;

  /**
   * Parses an element that an incremental source edit has just built the way the parser that built
   * this document does: its attributes, including type-specific ones such as an `<image>`
   * element's `href` that the generic attribute projection only stores, and the text of a
   * `<title>`, `<desc>` or `<metadata>` element. Unset for documents the parser did not build.
   *
   * Takes the current document source, the built element, and its XML node, and returns the first
   * error.
   */
  std::function<std::optional<ParseDiagnostic>(std::string_view, const SVGElement&,
                                               const xml::XMLNode&)>
      parseBuiltElement;

  /**
   * Parses the contents that only the parser projects, the text of a `<title>`, `<desc>` or
   * `<metadata>` element, after a source edit has changed them, the way the parser that built this
   * document does. The new text replaces the old. Unset for documents the parser did not build.
   *
   * Takes the current document source, the edited element, and its XML node, and returns an error,
   * keeping the old text and its reservation, if the new text exceeds the document's
   * content-projection budget.
   */
  std::function<std::optional<ParseDiagnostic>(std::string_view, const SVGElement&,
                                               const xml::XMLNode&)>
      parseEditedElementContents;

  /// Process-wide default callback type for \ref reapplyTypedAttribute.
  using DefaultTypedAttributeReapplierFn = TypedAttributeEdit (*)(std::string_view,
                                                                  const SVGElement&,
                                                                  const xml::XMLQualifiedNameRef&);

  /**
   * Register the process-wide default \ref reapplyTypedAttribute callback installed by
   * `//donner/svg/parser` at startup for documents constructed programmatically without
   * \ref parser::SVGParser.
   *
   * @param reapplier Non-null callback function pointer.
   */
  static void SetDefaultTypedAttributeReapplier(DefaultTypedAttributeReapplierFn reapplier);

  /**
   * Return the registered process-wide default \ref reapplyTypedAttribute callback installed by
   * `//donner/svg/parser` at startup.
   */
  static DefaultTypedAttributeReapplierFn DefaultTypedAttributeReapplier();

  /**
   * Re-derives the state of one type-specific attribute of an element, such as a marker's `refX`, a
   * polyline's `points` or a filter primitive's `dx`, after a mutation set or removed it, the way
   * the parser that built this document does: a removed or invalid value takes its initial value
   * exactly as a fresh parse gives. Every other attribute's state, including values set through the
   * typed setters, is untouched. Initialized from \ref DefaultTypedAttributeReapplier for
   * programmatic documents and overridden with the parse's \ref parser::SVGParser::Options for
   * parsed documents.
   *
   * Takes the current document source, the element and the edited attribute's name, and returns
   * whether that attribute is one of the element's type-specific attributes and, if its new value
   * did not parse, the error or warning.
   */
  std::function<TypedAttributeEdit(std::string_view, const SVGElement&,
                                   const xml::XMLQualifiedNameRef&)>
      reapplyTypedAttribute;

  /**
   * Get the entity with the given ID, using the internal id-to-entity mapping.
   *
   * A newly registered attached element replaces a detached mapping. Otherwise, duplicate IDs
   * retain the first registered mapping; use attached lookup when a held element may detach.
   *
   * @param id ID to find the entity for.
   */
  Entity getEntityById(const RcString& id) const {
    const auto it = elementsById_.find(id);
    return (it != elementsById_.end()) ? it->second.mapped : entt::null;
  }

  /// Returns true if any element has \p id, including duplicates that \ref getEntityById does not
  /// return and elements outside the document tree.
  bool hasElementWithId(const RcString& id) const { return elementsById_.contains(id); }

  /// Make \p id refer to \p entity, which must have that ID, instead of the element it refers to.
  void setEntityForId(const RcString& id, Entity entity) { elementsById_[id].mapped = entity; }

  /// Mark the backing document state as mutated.
  void bumpMutationRevision() const { getSharedDocumentState()->bumpMutationRevision(); }

  /// Non-owning lifetime identity for caches that must not retain the document.
  [[nodiscard]] std::weak_ptr<const void> documentIdentity() const { return documentState_; }

  /// Current mutation revision of the backing document.
  std::uint64_t mutationRevision() const { return getSharedDocumentState()->revision(); }

  /// Returns true if the current thread made changes that \ref mutationRevision does not count yet,
  /// because their mutation batch has not ended.
  bool hasUncountedMutation() const {
    return getSharedDocumentState()->currentThreadHasUncountedMutation();
  }

  /// Returns true if the current thread holds write access to the backing document.
  bool currentThreadHasWriteAccess() const {
    return getSharedDocumentState()->currentThreadHasWriteAccess();
  }

  /// Acquire write access to the backing document.
  DocumentWriteAccess writeAccess() const { return getSharedDocumentState()->write(); }

  /// Get detached-node collection state for the backing document.
  DetachedNodeState& detachedNodeState() const {
    return getSharedDocumentState()->detachedNodeState();
  }

  /// Returns true when detached-node collection is deferred for a snapshot or observer epoch.
  bool hasActiveDetachedNodeCollectionDeferral() const {
    return getSharedDocumentState()->hasActiveDetachedNodeCollectionDeferral();
  }

  /// Keep detached nodes alive until the result is destroyed, while the document calls user code.
  DetachedNodeCollectionDeferral deferDetachedNodeCollection() const {
    return getSharedDocumentState()->deferDetachedNodeCollection();
  }

  /// See \ref DocumentState::requestCreatedNodeSearch.
  void requestCreatedNodeSearch() const { getSharedDocumentState()->requestCreatedNodeSearch(); }

  /// See \ref DocumentState::hasCreatedNodeSearchRequest.
  bool hasCreatedNodeSearchRequest() const {
    return getSharedDocumentState()->hasCreatedNodeSearchRequest();
  }

  /// See \ref DocumentState::takeCreatedNodeSearchRequest.
  bool takeCreatedNodeSearchRequest() const {
    return getSharedDocumentState()->takeCreatedNodeSearchRequest();
  }

  /// Current detached-node collection epoch high-water.
  std::uint64_t activeDetachedNodeCollectionEpoch() const {
    return getSharedDocumentState()->activeDetachedNodeCollectionEpoch();
  }

private:
  /// Rehydrate the shared document state. Asserts if it has already been destroyed, which means
  /// that this object is likely invalid too.
  SVGDocumentHandle getSharedDocumentState() const {
    if (auto documentState = documentState_.lock()) {
      return documentState;
    } else {
      UTILS_RELEASE_ASSERT_MSG(false, "SVGDocument has already been destroyed");
    }
  }

  /// Rehydrate the shared_ptr for the Registry.
  std::shared_ptr<Registry> getSharedRegistry() const {
    return getSharedDocumentState()->sharedRegistry();
  }

  /// Called when an ID is added to an element.
  void onIdSet(Registry& registry, Entity entity) {
    auto& idComponent = registry.get<IdComponent>(entity);
    ElementsWithId& elements = elementsById_[idComponent.id()];
    ++elements.count;
    if (elements.mapped == entt::null || (!IsEntityAttachedToDocument(registry, elements.mapped) &&
                                          IsEntityAttachedToDocument(registry, entity))) {
      elements.mapped = entity;
    }
  }

  /// Called when an \ref IdComponent is replaced or changed in place. The old value is gone then,
  /// so the elements that have it could no longer be counted.
  void onIdUpdate(Registry& /*registry*/, Entity /*entity*/) {
    UTILS_RELEASE_ASSERT_MSG(false, "Remove the IdComponent and emplace a new one to change an ID");
  }

  /// Called when an ID is removed from an element.
  ///
  /// The registry removes the component only after all listeners of this signal ran. Do not look up
  /// the ID from another listener: until then a lookup may return \p entity or no element,
  /// depending on the order of the listeners and on other elements with the ID.
  void onIdDestroy(Registry& registry, Entity entity) {
    auto& idComponent = registry.get<IdComponent>(entity);
    const auto it = elementsById_.find(idComponent.id());
    if (it == elementsById_.end()) {
      return;
    }
    if (it->second.mapped == entity) {
      it->second.mapped = entt::null;
    }
    if (--it->second.count == 0) {
      elementsById_.erase(it);
    }
  }

  /// Shared document state reference, owned by SVGDocument and retained public DOM handles.
  std::weak_ptr<DocumentState> documentState_;

  /// The elements that have one ID, in or outside the document tree.
  struct ElementsWithId {
    Entity mapped = entt::null;  ///< What the ID refers to, null after that element lost the ID.
    std::size_t count = 0;       ///< Number of elements with the ID, always positive in the map.
  };

  /// Mapping from ID to the elements that have it.
  std::unordered_map<RcString, ElementsWithId> elementsById_;
};

}  // namespace donner::svg::components
