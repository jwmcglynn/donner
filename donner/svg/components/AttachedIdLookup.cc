#include "donner/svg/components/AttachedIdLookup.h"

#include <vector>

#include "donner/base/Utf8.h"
#include "donner/base/encoding/UrlDecode.h"
#include "donner/base/xml/components/TreeComponent.h"
#include "donner/svg/components/IdComponent.h"
#include "donner/svg/components/NodeLifetimeComponent.h"
#include "donner/svg/components/SVGDocumentContext.h"

namespace donner::svg::components {
namespace {

Entity FindAttachedEntityByIdInSubtree(Registry& registry, Entity root, const RcString& id) {
  if (root == entt::null || !registry.valid(root)) {
    return entt::null;
  }

  if (const auto* idComponent = registry.try_get<IdComponent>(root);
      idComponent != nullptr && idComponent->id() == id &&
      IsEntityAttachedToDocument(registry, root)) {
    return root;
  }

  const auto* tree = registry.try_get<donner::components::TreeComponent>(root);
  if (tree == nullptr) {
    return entt::null;
  }

  for (Entity child = tree->firstChild(); child != entt::null;
       child = registry.get<donner::components::TreeComponent>(child).nextSibling()) {
    const Entity match = FindAttachedEntityByIdInSubtree(registry, child, id);
    if (match != entt::null) {
      return match;
    }
  }

  return entt::null;
}

}  // namespace

Entity FindAttachedEntityById(Registry& registry, const RcString& id) {
  const auto* context = registry.ctx().find<const SVGDocumentContext>();
  if (context == nullptr) {
    return entt::null;
  }

  const Entity mappedEntity = context->getEntityById(id);
  if (IsEntityAttachedToDocument(registry, mappedEntity)) {
    return mappedEntity;
  }

  return FindFirstAttachedEntityById(registry, id);
}

Entity FindFirstAttachedEntityById(Registry& registry, const RcString& id) {
  const auto* context = registry.ctx().find<const SVGDocumentContext>();
  if (context == nullptr || !context->hasElementWithId(id)) {
    return entt::null;
  }
  return FindAttachedEntityByIdInSubtree(registry, context->rootEntity, id);
}

RcString DecodeFragmentId(std::string_view fragment) {
  const std::vector<uint8_t> bytes = UrlDecode(fragment);
  const std::string_view decoded(reinterpret_cast<const char*>(bytes.data()), bytes.size());
  if (decoded.find('\0') != std::string_view::npos || !Utf8::IsValidString(decoded)) {
    return RcString();
  }
  return RcString(decoded);
}

Entity FindAttachedEntityByFragment(Registry& registry, const RcString& fragment) {
  const RcString id = DecodeFragmentId(fragment);
  return id.empty() ? Entity(entt::null) : FindAttachedEntityById(registry, id);
}

}  // namespace donner::svg::components
