#include "donner/svg/SVGFEBlendElement.h"

#include <sstream>

#include "donner/svg/SVGDocument.h"
#include "donner/svg/components/filter/FilterPrimitiveComponent.h"

namespace donner::svg {

SVGFEBlendElement SVGFEBlendElement::CreateOn(EntityHandle handle) {
  CreateEntityOn(handle, Tag, Type);
  handle.emplace<components::FEBlendComponent>();
  return SVGFEBlendElement(handle);
}

MixBlendMode SVGFEBlendElement::mode() const {
  return components::FEBlendComponent::ModeFromAttribute(getAttribute("mode").value_or(""));
}

void SVGFEBlendElement::setMode(MixBlendMode value) {
  std::ostringstream keyword;
  keyword << value;

  DocumentMutationBatch mutation = handle_.mutationBatch();
  handle_.get_or_emplace<components::FEBlendComponent>(mutation.access()).mode = value;
  (void)setAttributeFromXMLMutation("mode", keyword.str());
  invalidateFilter();
}

}  // namespace donner::svg
