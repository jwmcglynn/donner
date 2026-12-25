#include "donner/svg/parser/PreserveAspectRatioParser.h"

#include <optional>
#include <string>
#include <vector>

#include "donner/base/RcString.h"
#include "donner/base/StringUtils.h"
#include "donner/css/ComponentValue.h"
#include "donner/css/parser/ValueParser.h"
#include "donner/svg/parser/CssAttributeText.h"

namespace donner::svg::parser {

namespace {

using Align = PreserveAspectRatio::Align;
using MeetOrSlice = PreserveAspectRatio::MeetOrSlice;

/// The `<align>` that \p ident names, if any.
std::optional<Align> AlignFromIdent(const RcString& ident) {
  if (ident == "none") {
    return Align::None;
  } else if (ident == "xMinYMin") {
    return Align::XMinYMin;
  } else if (ident == "xMidYMin") {
    return Align::XMidYMin;
  } else if (ident == "xMaxYMin") {
    return Align::XMaxYMin;
  } else if (ident == "xMinYMid") {
    return Align::XMinYMid;
  } else if (ident == "xMidYMid") {
    return Align::XMidYMid;
  } else if (ident == "xMaxYMid") {
    return Align::XMaxYMid;
  } else if (ident == "xMinYMax") {
    return Align::XMinYMax;
  } else if (ident == "xMidYMax") {
    return Align::XMidYMax;
  } else if (ident == "xMaxYMax") {
    return Align::XMaxYMax;
  }

  return std::nullopt;
}

/// The `<meetOrSlice>` that \p ident names, if any.
std::optional<MeetOrSlice> MeetOrSliceFromIdent(const RcString& ident) {
  if (ident == "meet") {
    return MeetOrSlice::Meet;
  } else if (ident == "slice") {
    return MeetOrSlice::Slice;
  }

  return std::nullopt;
}

/// The CSS component values of a `preserveAspectRatio` attribute, read one after the other.
class ComponentReader {
public:
  explicit ComponentReader(std::string_view str)
      : str_(str), components_(css::parser::ValueParser::Parse(CssAttributeText(str).text())) {}

  /// Skip to the next component value that is not white space. Returns false at the end.
  bool skipWhitespace() {
    while (index_ < components_.size() && components_[index_].isToken<css::Token::Whitespace>()) {
      ++index_;
    }
    return index_ < components_.size();
  }

  /// The identifier at the current position, or an empty string for any other component value.
  RcString ident() const {
    const auto* token = components_[index_].tryGetToken<css::Token::Ident>();
    return token ? token->value : RcString();
  }

  /// Go to the next component value.
  void advance() { ++index_; }

  /// Byte offset of the current component value, or the length of the attribute at the end.
  size_t offset() const { return offsetOf(index_); }

  /// Error about the current component value, which is quoted after \p reason.
  ParseDiagnostic invalid(std::string_view reason) const {
    const size_t start = offset();
    // Leave out the comments between this value and the next one.
    const CssAttributeText attribute(str_);
    const size_t length =
        StringUtils::TrimCssWhitespace(attribute.text().substr(start, offsetOf(index_ + 1) - start))
            .size();
    const size_t end = start + length;
    ParseDiagnostic err;
    err.reason = std::string(reason) + ": '" + std::string(str_.substr(start, length)) + "'";
    err.range = {FileOffset::Offset(start), FileOffset::Offset(end)};
    return err;
  }

private:
  size_t offsetOf(size_t index) const {
    return index < components_.size() ? components_[index].sourceOffset().offset.value()
                                      : str_.size();
  }

  std::string_view str_;
  std::vector<css::ComponentValue> components_;
  size_t index_ = 0;
};

}  // namespace

ParseResult<PreserveAspectRatio> PreserveAspectRatioParser::Parse(std::string_view str) {
  ComponentReader reader(str);
  if (!reader.skipWhitespace()) {
    ParseDiagnostic err;
    err.reason = "Unexpected end of string instead of align";
    err.range = {FileOffset::EndOfString(), FileOffset::EndOfString()};
    return err;
  }

  const std::optional<Align> align = AlignFromIdent(reader.ident());
  if (!align) {
    return reader.invalid("Invalid align");
  }
  PreserveAspectRatio result;
  result.align = *align;
  reader.advance();

  if (!reader.skipWhitespace()) {
    return result;
  }

  const std::optional<MeetOrSlice> meetOrSlice = MeetOrSliceFromIdent(reader.ident());
  if (!meetOrSlice) {
    return reader.invalid("Invalid meetOrSlice");
  }
  result.meetOrSlice = *meetOrSlice;
  reader.advance();

  const size_t end = reader.offset();
  if (reader.skipWhitespace()) {
    ParseDiagnostic err;
    err.reason = "End of attribute expected";
    err.range = {FileOffset::Offset(end), FileOffset::Offset(end + 1)};
    return err;
  }

  return result;
}

}  // namespace donner::svg::parser
