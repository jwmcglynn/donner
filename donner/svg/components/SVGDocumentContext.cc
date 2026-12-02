#include "donner/svg/components/SVGDocumentContext.h"

#include <atomic>

namespace donner::svg::components {

namespace {

std::atomic<SVGDocumentContext::DefaultTypedAttributeReapplierFn>&
DefaultTypedAttributeReapplierSlot() {
  static std::atomic<SVGDocumentContext::DefaultTypedAttributeReapplierFn> slot{nullptr};
  return slot;
}

}  // namespace

SVGDocumentContext::SVGDocumentContext(InternalCtorTag, SVGDocumentHandle documentState)
    : documentState_(documentState) {
  if (const auto defaultReapplier = DefaultTypedAttributeReapplier()) {
    reapplyTypedAttribute = defaultReapplier;
  }
  std::shared_ptr<Registry> registry = documentState->sharedRegistry();
  registry->on_construct<IdComponent>().connect<&SVGDocumentContext::onIdSet>(this);
  registry->on_destroy<IdComponent>().connect<&SVGDocumentContext::onIdDestroy>(this);
}

void SVGDocumentContext::SetDefaultTypedAttributeReapplier(
    DefaultTypedAttributeReapplierFn reapplier) {
  DefaultTypedAttributeReapplierSlot().store(reapplier, std::memory_order_release);
}

SVGDocumentContext::DefaultTypedAttributeReapplierFn
SVGDocumentContext::DefaultTypedAttributeReapplier() {
  return DefaultTypedAttributeReapplierSlot().load(std::memory_order_acquire);
}

}  // namespace donner::svg::components
