#include "donner/base/parser/LengthParser.h"

#include <algorithm>

#include "donner/base/StringUtils.h"
#include "donner/base/parser/details/ParserBase.h"

namespace donner::parser {

namespace {

bool IsAsciiLetter(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

size_t ScanUnitIdentLength(std::string_view suffix) {
  size_t identLen = 0;
  while (identLen < suffix.size() && IsAsciiLetter(suffix[identLen])) {
    ++identLen;
  }
  return identLen;
}

std::optional<Lengthd::Unit> parseUnit(std::string_view suffix, size_t* charsConsumed) {
  if (suffix.empty()) {
    return std::nullopt;
  }

  if (suffix[0] == '%') {
    *charsConsumed = 1;
    return Lengthd::Unit::Percent;
  }

  // Scan the entire contiguous ASCII letter unit identifier so longer CSS Values 4 units
  // (e.g. `svmin`, `rcap`, `rlh`) never collide with shorter prefixes or trailing garbage.
  const size_t identLen = ScanUnitIdentLength(suffix);

  constexpr size_t kMaxLength = 5;
  if (identLen == 0 || identLen > kMaxLength) {
    return std::nullopt;
  }

  struct SuffixMap {
    Lengthd::Unit unit;
    std::string_view suffix;
  };

  static constexpr const SuffixMap kSuffixMap[] = {
      {Lengthd::Unit::Cm, "cm"},        //
      {Lengthd::Unit::Mm, "mm"},        //
      {Lengthd::Unit::Q, "q"},          //
      {Lengthd::Unit::In, "in"},        //
      {Lengthd::Unit::Pc, "pc"},        //
      {Lengthd::Unit::Pt, "pt"},        //
      {Lengthd::Unit::Px, "px"},        //
      {Lengthd::Unit::Em, "em"},        //
      {Lengthd::Unit::Ex, "ex"},        //
      {Lengthd::Unit::Ch, "ch"},        //
      {Lengthd::Unit::Rem, "rem"},      //
      {Lengthd::Unit::Vw, "vw"},        //
      {Lengthd::Unit::Vh, "vh"},        //
      {Lengthd::Unit::Vmin, "vmin"},    //
      {Lengthd::Unit::Vmax, "vmax"},    //
      {Lengthd::Unit::Cap, "cap"},      //
      {Lengthd::Unit::Ic, "ic"},        //
      {Lengthd::Unit::Lh, "lh"},        //
      {Lengthd::Unit::Rex, "rex"},      //
      {Lengthd::Unit::Rcap, "rcap"},    //
      {Lengthd::Unit::Rch, "rch"},      //
      {Lengthd::Unit::Ric, "ric"},      //
      {Lengthd::Unit::Rlh, "rlh"},      //
      {Lengthd::Unit::Vi, "vi"},        //
      {Lengthd::Unit::Vb, "vb"},        //
      {Lengthd::Unit::Svw, "svw"},      //
      {Lengthd::Unit::Svh, "svh"},      //
      {Lengthd::Unit::Svi, "svi"},      //
      {Lengthd::Unit::Svb, "svb"},      //
      {Lengthd::Unit::Svmin, "svmin"},  //
      {Lengthd::Unit::Svmax, "svmax"},  //
      {Lengthd::Unit::Lvw, "lvw"},      //
      {Lengthd::Unit::Lvh, "lvh"},      //
      {Lengthd::Unit::Lvi, "lvi"},      //
      {Lengthd::Unit::Lvb, "lvb"},      //
      {Lengthd::Unit::Lvmin, "lvmin"},  //
      {Lengthd::Unit::Lvmax, "lvmax"},  //
      {Lengthd::Unit::Dvw, "dvw"},      //
      {Lengthd::Unit::Dvh, "dvh"},      //
      {Lengthd::Unit::Dvi, "dvi"},      //
      {Lengthd::Unit::Dvb, "dvb"},      //
      {Lengthd::Unit::Dvmin, "dvmin"},  //
      {Lengthd::Unit::Dvmax, "dvmax"},  //
  };

  const std::string token = StringUtils::ToLowerAscii(suffix.substr(0, identLen));

  for (const auto& unit : kSuffixMap) {
    if (token == unit.suffix) {
      *charsConsumed = identLen;
      return unit.unit;
    }
  }

  return std::nullopt;
}

}  // namespace

/**
 * Implementation of the LengthParser.
 */
class LengthParserImpl : public ParserBase {
public:
  /**
   * Construct a new LengthParser implementation object.
   *
   * @param str String to parse.
   * @param options Parser options.
   */
  LengthParserImpl(std::string_view str, LengthParser::Options options)
      : ParserBase(str), options_(options) {}

  /**
   * Parse a length and return the result or error.
   */
  ParseResult<LengthParser::Result> parse() {
    LengthParser::Result result;

    auto maybeNumber = readNumber();
    if (maybeNumber.hasError()) {
      return std::move(maybeNumber.error());
    }

    const double number = maybeNumber.result();
    if (remaining_.empty() || isWhitespace(remaining_[0])) {
      if (unitRequired(number)) {
        if (remaining_.empty()) {
          return ParseDiagnostic::Error(
              "Unit expected", SourceRange{FileOffset::EndOfString(), FileOffset::EndOfString()});
        } else {
          return ParseDiagnostic::Error("Unit expected", currentRange(0, 1));
        }
      }

      result.length.value = number;
      result.consumedChars = consumedChars();
      return result;
    }

    size_t charsConsumed = 0;
    const size_t unitStartOffset = consumedChars();
    if (auto maybeUnit = parseUnit(remaining_, &charsConsumed)) {
      remaining_.remove_prefix(charsConsumed);
      result.consumedChars = consumedChars();
      result.length.value = number;
      result.length.unit = maybeUnit.value();

      if (options_.limitUnitToPercentage && result.length.unit != Lengthd::Unit::Percent) {
        return ParseDiagnostic::Error(
            "Unexpected unit, expected percentage",
            SourceRange{FileOffset::Offset(unitStartOffset), currentOffset()});
      }

      return result;
    }

    if (unitRequired(number)) {
      // Range covers up to the end of what could be a unit (up to 5 chars for longest units).
      const size_t unitLen = std::min(remaining_.size(), size_t{5});
      return ParseDiagnostic::Error("Invalid unit", currentRange(0, static_cast<int>(unitLen)));
    } else {
      result.length.value = number;
      result.consumedChars = consumedChars();
      return result;
    }
  }

  /**
   * Check if a unit is required for the given number.
   *
   * @param number Number to check.
   */
  bool unitRequired(double number) const { return !(number == 0.0 || options_.unitOptional); }

private:
  LengthParser::Options options_;
};

ParseResult<LengthParser::Result> LengthParser::Parse(std::string_view str,
                                                      LengthParser::Options options) {
  LengthParserImpl parser(str, options);
  return parser.parse();
}

std::optional<Lengthd::Unit> LengthParser::ParseUnit(std::string_view str) {
  size_t charsConsumed = 0;
  if (auto maybeUnit = parseUnit(str, &charsConsumed)) {
    if (charsConsumed == str.size()) {
      return maybeUnit;
    }
  }

  return std::nullopt;
}

}  // namespace donner::parser
