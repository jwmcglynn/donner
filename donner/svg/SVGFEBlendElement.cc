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
  (void)setAttribute("mode", keyword.str());
}

}  // namespace donner::svg
