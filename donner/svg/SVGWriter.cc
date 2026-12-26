#include "donner/svg/SVGWriter.h"

#include "donner/base/xml/internal/XMLWriterEntity.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/components/ElementTypeComponent.h"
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

}  // namespace

Expected<std::string, xml::WriteError> WriteSvg(const SVGDocument& document) {
  DocumentReadAccess access = document.readAccess();
  xml::internal::XmlEntityWriteOptions options;
  options.skipEntity = &IsShadowEntity;
  options.isElementEntity = &IsSvgElementEntity;
  options.addSvgXmlnsIfMissing = true;
  return xml::internal::WriteXmlEntity(document.rootEntityHandle(), options);
}

}  // namespace donner::svg
