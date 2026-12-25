#include "donner/svg/SVGFETurbulenceElement.h"

#include "donner/svg/FilterAttributes.h"
#include "donner/svg/SVGDocument.h"
#include "donner/svg/components/filter/FilterPrimitiveComponent.h"

namespace donner::svg {

SVGFETurbulenceElement SVGFETurbulenceElement::CreateOn(EntityHandle handle) {
  CreateEntityOn(handle, Tag, Type);
  handle.emplace<components::FETurbulenceComponent>();
  return SVGFETurbulenceElement(handle);
}

double SVGFETurbulenceElement::baseFrequencyX() const {
  return details::ParseAuthoredAttribute<components::FETurbulenceComponent>(*this, "baseFrequency")
      .baseFrequencyX;
}

double SVGFETurbulenceElement::baseFrequencyY() const {
  return details::ParseAuthoredAttribute<components::FETurbulenceComponent>(*this, "baseFrequency")
      .baseFrequencyY;
}

void SVGFETurbulenceElement::setBaseFrequency(double valueX, double valueY) {
  details::SetFilterNumberPair<components::FETurbulenceComponent>(*this, "baseFrequency", valueX,
                                                                  valueY);
}

int SVGFETurbulenceElement::numOctaves() const {
  return details::ParseAuthoredAttribute<components::FETurbulenceComponent>(*this, "numOctaves")
      .numOctaves;
}

void SVGFETurbulenceElement::setNumOctaves(int value) {
  details::SetFilterNumber<components::FETurbulenceComponent>(*this, "numOctaves", value);
}

double SVGFETurbulenceElement::seed() const {
  return details::ParseAuthoredAttribute<components::FETurbulenceComponent>(*this, "seed").seed;
}

void SVGFETurbulenceElement::setSeed(double value) {
  details::SetFilterNumber<components::FETurbulenceComponent>(*this, "seed", value);
}

bool SVGFETurbulenceElement::stitchTiles() const {
  return details::ParseAuthoredAttribute<components::FETurbulenceComponent>(*this, "stitchTiles")
      .stitchTiles;
}

void SVGFETurbulenceElement::setStitchTiles(bool value) {
  details::SetFilterKeyword<components::FETurbulenceComponent>(*this, "stitchTiles",
                                                               value ? "stitch" : "noStitch");
}

TurbulenceType SVGFETurbulenceElement::turbulenceType() const {
  return details::ParseAuthoredAttribute<components::FETurbulenceComponent>(*this, "type").type;
}

void SVGFETurbulenceElement::setTurbulenceType(TurbulenceType value) {
  details::SetFilterKeyword<components::FETurbulenceComponent>(
      *this, "type", KeywordFromEnum(kTurbulenceTypeKeywords, value));
}

}  // namespace donner::svg
