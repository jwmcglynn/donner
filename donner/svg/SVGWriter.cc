#include "donner/svg/SVGWriter.h"

#include <optional>
#include <string>
#include <utility>

#include "donner/base/xml/XMLNodeTypeComponent.h"
#include "donner/base/xml/components/TreeComponent.h"
#include "donner/base/xml/internal/XMLWriterEntity.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/components/ElementTypeComponent.h"
#include "donner/svg/components/StylesheetComponent.h"
#include "donner/svg/components/shadow/ShadowEntityComponent.h"

namespace donner::svg {
namespace {

bool IsShadowEntity(const Registry& registry, Entity entity) {
  return registry.all_of<components::ShadowEntityComponent>(entity) ||
         registry.all_of<components::ShadowTreeRootComponent>(entity);
}

bool IsSvgElementEntity(const Registry& registry, Entity entity) {
  return registry.all_of<components::ElementTypeComponent>(entity);
}

bool IsAttachedPrologXmlStylesheet(const Registry& registry, Entity entity) {
  const auto* nodeType = registry.try_get<xml::components::XMLNodeTypeComponent>(entity);
  if (nodeType == nullptr || nodeType->type() != xml::XMLNodeType::ProcessingInstruction) {
    return false;
  }
  const auto* tree = registry.try_get<donner::components::TreeComponent>(entity);
  const auto* sheet = registry.try_get<components::StylesheetComponent>(entity);
  return tree != nullptr && tree->tagName().name == "xml-stylesheet" && sheet != nullptr &&
         sheet->isDocumentLinkedStylesheet;
}

std::optional<xml::WriteError> AppendPrologXmlStylesheets(
    const EntityHandle rootHandle, const xml::internal::XmlEntityWriteOptions& options,
    std::string& out) {
  const Registry& registry = *rootHandle.registry();
  const auto* rootTree = registry.try_get<donner::components::TreeComponent>(rootHandle.entity());
  if (rootTree == nullptr || rootTree->parent() == entt::null) {
    return std::nullopt;
  }
  const auto* parentTree = registry.try_get<donner::components::TreeComponent>(rootTree->parent());
  if (parentTree == nullptr) {
    return std::nullopt;
  }

  for (Entity child = parentTree->firstChild(); child != entt::null && child != rootHandle.entity();
       child = registry.get<donner::components::TreeComponent>(child).nextSibling()) {
    if (!IsAttachedPrologXmlStylesheet(registry, child)) {
      continue;
    }
    Expected<std::string, xml::WriteError> pi =
        xml::internal::WriteXmlEntity(EntityHandle(*rootHandle.registry(), child), options);
    if (!pi.has_value()) {
      return std::move(pi.error());
    }
    out.append(pi.value());
  }
  return std::nullopt;
}

}  // namespace

Expected<std::string, xml::WriteError> WriteSvg(const SVGDocument& document) {
  DocumentReadAccess access = document.readAccess();
  xml::internal::XmlEntityWriteOptions options;
  options.skipEntity = &IsShadowEntity;
  options.isElementEntity = &IsSvgElementEntity;
  options.addSvgXmlnsIfMissing = true;

  const EntityHandle rootHandle = document.rootEntityHandle();
  std::string out;
  if (std::optional<xml::WriteError> err = AppendPrologXmlStylesheets(rootHandle, options, out)) {
    return Unexpected(std::move(*err));
  }
  Expected<std::string, xml::WriteError> root = xml::internal::WriteXmlEntity(rootHandle, options);
  if (!root.has_value()) {
    return Unexpected(std::move(root.error()));
  }
  out.append(root.value());
  return out;
}

}  // namespace donner::svg
