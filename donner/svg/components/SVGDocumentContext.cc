#include "donner/svg/components/SVGDocumentContext.h"

namespace donner::svg::components {

SVGDocumentContext::SVGDocumentContext(InternalCtorTag, SVGDocumentHandle documentState)
    : documentState_(documentState) {
  std::shared_ptr<Registry> registry = documentState->sharedRegistry();
  registry->on_construct<IdComponent>().connect<&SVGDocumentContext::onIdSet>(this);
  registry->on_update<IdComponent>().connect<&SVGDocumentContext::onIdUpdate>(this);
  registry->on_destroy<IdComponent>().connect<&SVGDocumentContext::onIdDestroy>(this);
}

}  // namespace donner::svg::components
