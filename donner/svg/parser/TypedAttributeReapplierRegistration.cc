/// @file
/// Registers the default SVG attribute parser callback so documents created programmatically
/// without SVGParser::ParseSVG still interpret element-specific typed attributes on setAttribute
/// and removeAttribute.
#include "donner/base/ParseWarningSink.h"
#include "donner/svg/components/SVGDocumentContext.h"
#include "donner/svg/parser/AttributeParser.h"
#include "donner/svg/parser/details/SVGParserContext.h"

namespace donner::svg::parser {
namespace {

components::TypedAttributeEdit ReapplyTypedAttributeDefault(std::string_view source,
                                                            const SVGElement& element,
                                                            const xml::XMLQualifiedNameRef& name) {
  ParseWarningSink warnings;
  SVGParserContext context(source, warnings, SVGParser::Options{});
  SVGElement mutableElement = element;
  return AttributeParser::ReapplyTypedAttribute(context, mutableElement, name);
}

struct DefaultTypedAttributeReapplierRegistrar {
  DefaultTypedAttributeReapplierRegistrar() {
    components::SVGDocumentContext::SetDefaultTypedAttributeReapplier(
        &ReapplyTypedAttributeDefault);
  }
};

const DefaultTypedAttributeReapplierRegistrar kRegistrar;

}  // namespace
}  // namespace donner::svg::parser
