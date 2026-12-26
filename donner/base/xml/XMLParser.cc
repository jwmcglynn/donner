#include "donner/base/xml/XMLParser.h"

#include <algorithm>
#include <atomic>
#include <cassert>  // For assert
#include <cstddef>
#include <cstdint>
#include <cstdlib>  // For std::size_t
#include <iterator>
#include <memory>
#include <string>
#include <string_view>

#include "donner/base/ChunkedString.h"
#include "donner/base/FileOffset.h"
#include "donner/base/MathUtils.h"
#include "donner/base/ParseDiagnostic.h"
#include "donner/base/RcString.h"
#include "donner/base/RcStringOrRef.h"
#include "donner/base/Utf8.h"
#include "donner/base/Utils.h"
#include "donner/base/parser/IntegerParser.h"
#include "donner/base/parser/LineOffsets.h"
#include "donner/base/xml/XMLDocument.h"
#include "donner/base/xml/XMLEscape.h"
#include "donner/base/xml/XMLNode.h"
#include "donner/base/xml/XMLQualifiedName.h"
#include "donner/base/xml/components/EntityDeclarationsContext.h"
#include "donner/base/xml/components/XMLDocumentContext.h"
#include "donner/base/xml/components/XMLNamespaceContext.h"

namespace donner::xml {

/// Source policy owns no document or source store, so it cannot retain an obsolete registry.
struct XMLSourceParseOptions {
  XMLParser::Options options;
  std::weak_ptr<const XMLSourceStore> sourceStore;
};

using donner::ParseDiagnostic;
using donner::ParseResult;

namespace {

std::atomic<std::uint64_t> gPublicParseInvocations{0};

/// The maximum length for a string's entity resolution, to prevent "fork bomb" style attacks like
/// "Billion Laughs".
/// @see https://en.wikipedia.org/wiki/Billion_laughs_attack
static constexpr size_t kMaxEntityResolutionLength = 1024 * 64;  // 64KB

// LCOV_EXCL_START: Compile-time only
template <typename Lambda>
constexpr std::array<unsigned char, 256> BuildLookupTable(Lambda lambda) {
  std::array<unsigned char, 256> table = {};
  for (int i = 0; i < 256; ++i) {
    table[i] = lambda(static_cast<char>(i)) ? 1 : 0;
  }
  return table;
}
// LCOV_EXCL_STOP

/// Finds the '>' that ends <!ENTITY, skipping any '>' inside quoted text.
/// Returns std::string_view::npos if none found.
static size_t FindEntityDeclEnd(const ChunkedString& text, size_t start) {
  // We assume text.substr(start) begins after "<!ENTITY".
  // We'll track whether we are in a single-quote or double-quote section.
  bool inSingleQuote = false;
  bool inDoubleQuote = false;

  for (size_t pos = start; pos < text.size(); ++pos) {
    const char c = text[pos];
    if (c == '\0') {
      // Defensive check for null char
      break;
    }
    if (!inSingleQuote && !inDoubleQuote) {
      // Not in quotes:
      if (c == '\'') {
        inSingleQuote = true;
      } else if (c == '"') {
        inDoubleQuote = true;
      } else if (c == '>') {
        return pos;
      }
    } else if (inSingleQuote) {
      // Inside single quotes
      if (c == '\'') {
        inSingleQuote = false;
      }
    } else {
      // Inside double quotes
      if (c == '"') {
        inDoubleQuote = false;
      }
    }
  }
  return std::string_view::npos;
}

struct ParsedAttribute {
  XMLQualifiedNameRef name;
  RcStringOrRef value;
  SourceRange fullRange;
  SourceRange valueRange;
  char quote = '"';
};

std::optional<SourceRange> MakeTrimmedRange(FileOffset start, FileOffset end,
                                            std::size_t trimStart = 0, std::size_t trimEnd = 0) {
  if (!start.offset.has_value() || !end.offset.has_value() || *end.offset < trimEnd ||
      *end.offset < *start.offset + trimStart || *end.offset - trimEnd < *start.offset) {
    return std::nullopt;
  }

  const std::size_t rangeStart = *start.offset + trimStart;
  const std::size_t rangeEnd = *end.offset - trimEnd;
  if (rangeEnd < rangeStart) {
    return std::nullopt;
  }

  return SourceRange{FileOffset::Offset(rangeStart), FileOffset::Offset(rangeEnd)};
}

/// Returns true if the Unicode codepoint is a valid NameStartChar per XML 1.0 production [4].
/// @see https://www.w3.org/TR/xml/#NT-NameStartChar
///
/// NameStartChar ::= ":" | [A-Z] | "_" | [a-z] | [#xC0-#xD6] | [#xD8-#xF6] | [#xF8-#x2FF] |
///                   [#x370-#x37D] | [#x37F-#x1FFF] | [#x200C-#x200D] | [#x2070-#x218F] |
///                   [#x2C00-#x2FEF] | [#x3001-#xD7FF] | [#xF900-#xFDCF] | [#xFDF0-#xFFFD] |
///                   [#x10000-#xEFFFF]
bool IsNameStartChar(char32_t ch) {
  // clang-format off
  return ch == ':' ||
         (ch >= 'A' && ch <= 'Z') ||
         ch == '_' ||
         (ch >= 'a' && ch <= 'z') ||
         (ch >= 0xC0 && ch <= 0xD6) ||
         (ch >= 0xD8 && ch <= 0xF6) ||
         (ch >= 0xF8 && ch <= 0x2FF) ||
         (ch >= 0x370 && ch <= 0x37D) ||
         (ch >= 0x37F && ch <= 0x1FFF) ||
         (ch >= 0x200C && ch <= 0x200D) ||
         (ch >= 0x2070 && ch <= 0x218F) ||
         (ch >= 0x2C00 && ch <= 0x2FEF) ||
         (ch >= 0x3001 && ch <= 0xD7FF) ||
         (ch >= 0xF900 && ch <= 0xFDCF) ||
         (ch >= 0xFDF0 && ch <= 0xFFFD) ||
         (ch >= 0x10000 && ch <= 0xEFFFF);
  // clang-format on
}

/// Returns true if the Unicode codepoint is a valid NameChar per XML 1.0 production [4a].
/// @see https://www.w3.org/TR/xml/#NT-NameChar
///
/// NameChar ::= NameStartChar | "-" | "." | [0-9] | #xB7 | [#x0300-#x036F] | [#x203F-#x2040]
bool IsNameChar(char32_t ch) {
  // clang-format off
  return IsNameStartChar(ch) ||
         ch == '-' ||
         ch == '.' ||
         (ch >= '0' && ch <= '9') ||
         ch == 0xB7 ||
         (ch >= 0x0300 && ch <= 0x036F) ||
         (ch >= 0x203F && ch <= 0x2040);
  // clang-format on
}

/// Returns true if the ASCII character (< 0x80) is a valid NameStartChar, excluding ':'.
/// Used as a fast path for single-byte characters; ':' is handled separately for namespace parsing.
bool IsAsciiNameStartCharNoColon(char ch) {
  return (ch >= 'A' && ch <= 'Z') || ch == '_' || (ch >= 'a' && ch <= 'z');
}

/// Returns true if the ASCII character (< 0x80) is a valid NameChar, excluding ':'.
bool IsAsciiNameCharNoColon(char ch) {
  return IsAsciiNameStartCharNoColon(ch) || ch == '-' || ch == '.' || (ch >= '0' && ch <= '9');
}

/// Detects digits for numeric entities (0-9, a-f, A-F)
struct DigitsPredicate {
  /// Digits (0-9, a-f, A-F for hex values)
  static constexpr std::array<unsigned char, 256> kLookupDigits = BuildLookupTable([](char ch) {
    return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F');
  });

  static unsigned char test(char ch) { return kLookupDigits[static_cast<unsigned char>(ch)]; }
};

/// Detects text data between nodes, e.g. between <tag> and </tag>, including entities (anything
/// but `<` `\0`)
struct TextPredicate {
  /// Text (i.e. PCDATA) (anything but `<` `\0`)
  static constexpr std::array<unsigned char, 256> kLookupText =
      BuildLookupTable([](char ch) { return ch != '<' && ch != '\0'; });

  static bool test(char ch) { return kLookupText[static_cast<unsigned char>(ch)] != 0; }
};

/// Detects text data within nodes, e.g. between <tag> and </tag> which does not require
/// reprocessing (anything but `<` `\0` `&`)
struct TextNoEntityPredicate {
  /// Text (i.e. PCDATA) that does not require reprocessing (anything but `<` `\0` `&`)
  static constexpr std::array<unsigned char, 256> kLookupTextNoEntity =
      BuildLookupTable([](char ch) { return ch != '<' && ch != '\0' && ch != '&'; });

  static bool test(char ch) { return kLookupTextNoEntity[static_cast<unsigned char>(ch)] != 0; }
};

/// Matches quoted attribute value characters (any character except `\0` or the closing quote)
template <char Quote>
struct QuotedStringPredicate {
  /// Quoted string contents (anything but the quote and `\0`)
  static constexpr std::array<unsigned char, 256> kLookupStringData =
      BuildLookupTable([](char ch) { return ch != Quote && ch != '\0'; });

  static bool test(char ch) { return kLookupStringData[static_cast<unsigned char>(ch)] != 0; }
};

/// Matches quoted attribute value characters except entity references (e.g. `&amp;`), any
/// character except `&`, `\0`, or the closing quote.
template <char Quote>
struct QuotedStringNoEntityPredicate {
  /// Quoted string contents which does not require processing (anything but the quote and `\0`
  /// `&`)
  static constexpr std::array<unsigned char, 256> kLookupStringDataNoEntity =
      BuildLookupTable([](char ch) { return ch != Quote && ch != '\0' && ch != '&'; });

  static bool test(char ch) {
    return kLookupStringDataNoEntity[static_cast<unsigned char>(ch)] != 0;
  }
};

/// Matches characters except `\0`.
struct AnyPredicate {
  static bool test(char ch) { return ch != '\0'; }
};

/// Matches characters except parameter entity references (e.g. `%amp;`), any character except `%`
/// and `\0`.
struct NoParameterEntityPredicate {
  /// Quoted string contents which does not require processing (anything but `%` and `\0`)
  static constexpr std::array<unsigned char, 256> kLookupNoEntity =
      BuildLookupTable([](char ch) { return ch != '%' && ch != '\0'; });

  static bool test(char ch) { return kLookupNoEntity[static_cast<unsigned char>(ch)] != 0; }
};

enum class DetectedInputEncoding {
  Utf8,
  Utf16LeBom,
  Utf16BeBom,
  Utf16LeNoBom,
  Utf16BeNoBom,
};

DetectedInputEncoding DetectInputEncoding(std::string_view source) {
  using std::string_view_literals::operator""sv;
  if (source.starts_with("\xFF\xFE"sv)) {
    return DetectedInputEncoding::Utf16LeBom;
  }
  if (source.starts_with("\xFE\xFF"sv)) {
    return DetectedInputEncoding::Utf16BeBom;
  }
  if (source.starts_with("\x3C\x00\x3F\x00"sv)) {
    return DetectedInputEncoding::Utf16LeNoBom;
  }
  if (source.starts_with("\x00\x3C\x00\x3F"sv)) {
    return DetectedInputEncoding::Utf16BeNoBom;
  }
  return DetectedInputEncoding::Utf8;
}

uint16_t ReadUtf16CodeUnit(std::string_view input, std::size_t offset, bool littleEndian) {
  const auto b0 = static_cast<uint16_t>(static_cast<unsigned char>(input[offset]));
  const auto b1 = static_cast<uint16_t>(static_cast<unsigned char>(input[offset + 1]));
  return littleEndian ? static_cast<uint16_t>(b0 | (b1 << 8))
                      : static_cast<uint16_t>((b0 << 8) | b1);
}

bool IsCompatibleDeclaredEncoding(DetectedInputEncoding detected, const RcString& declared) {
  switch (detected) {
    case DetectedInputEncoding::Utf8: return declared.equalsLowercase("utf-8");
    case DetectedInputEncoding::Utf16LeBom:
    case DetectedInputEncoding::Utf16LeNoBom:
      return declared.equalsLowercase("utf-16") || declared.equalsLowercase("utf-16le");
    case DetectedInputEncoding::Utf16BeBom:
    case DetectedInputEncoding::Utf16BeNoBom:
      return declared.equalsLowercase("utf-16") || declared.equalsLowercase("utf-16be");
  }
  return false;
}

ParseResult<char32_t> DecodeUtf16Scalar(std::string_view input, std::size_t& offset,
                                        bool littleEndian, const std::string& decodedSoFar) {
  const uint16_t first = ReadUtf16CodeUnit(input, offset, littleEndian);
  if (first >= 0xDC00 && first <= 0xDFFF) {
    return ParseDiagnostic::Error(
        "Invalid UTF-16 sequence: unpaired low surrogate",
        parser::LineOffsets(decodedSoFar).fileOffset(decodedSoFar.size()));
  }

  if (first >= 0xD800 && first <= 0xDBFF) {
    if (input.size() - offset < 4) {
      return ParseDiagnostic::Error(
          "Invalid UTF-16 sequence: unpaired high surrogate",
          parser::LineOffsets(decodedSoFar).fileOffset(decodedSoFar.size()));
    }
    const uint16_t second = ReadUtf16CodeUnit(input, offset + 2, littleEndian);
    if (second < 0xDC00 || second > 0xDFFF) {
      return ParseDiagnostic::Error(
          "Invalid UTF-16 sequence: unpaired high surrogate",
          parser::LineOffsets(decodedSoFar).fileOffset(decodedSoFar.size()));
    }
    offset += 4;
    return static_cast<char32_t>(0x10000 + ((static_cast<char32_t>(first - 0xD800) << 10) |
                                            static_cast<char32_t>(second - 0xDC00)));
  }

  offset += 2;
  return static_cast<char32_t>(first);
}

std::size_t Utf8EncodedLength(char32_t codepoint) {
  if (codepoint <= 0x7F) {
    return 1;
  }
  if (codepoint <= 0x7FF) {
    return 2;
  }
  if (codepoint <= 0xFFFF) {
    return 3;
  }
  return 4;
}

ParseResult<std::string> TranscodeUtf16ToUtf8(std::string_view input,
                                              DetectedInputEncoding encoding,
                                              std::size_t maximumOutputSize) {
  const bool littleEndian = (encoding == DetectedInputEncoding::Utf16LeBom ||
                             encoding == DetectedInputEncoding::Utf16LeNoBom);
  const std::size_t startOffset = (encoding == DetectedInputEncoding::Utf16LeBom ||
                                   encoding == DetectedInputEncoding::Utf16BeBom)
                                      ? 2
                                      : 0;
  if ((input.size() - startOffset) % 2 != 0) {
    return ParseDiagnostic::Error("Invalid UTF-16 sequence: odd byte count",
                                  FileOffset::Offset(input.size() - 1));
  }

  std::string output;
  output.reserve(std::min(input.size() - startOffset, maximumOutputSize));

  std::size_t offset = startOffset;
  while (offset < input.size()) {
    auto maybeScalar = DecodeUtf16Scalar(input, offset, littleEndian, output);
    if (maybeScalar.hasError()) {
      return std::move(maybeScalar.error());
    }
    const char32_t codepoint = maybeScalar.result();
    if (!IsValidXmlCharacter(codepoint)) {
      return ParseDiagnostic::Error("Invalid XML character",
                                    parser::LineOffsets(output).fileOffset(output.size()));
    }

    if (Utf8EncodedLength(codepoint) > maximumOutputSize - output.size()) {
      return ParseDiagnostic::Error("XML source exceeds maximum input size", FileOffset::Offset(0));
    }
    Utf8::Append(codepoint, std::back_inserter(output));
  }

  return output;
}

/// Reject invalid source bytes before allocating parser-owned source or document state.
std::optional<ParseDiagnostic> ValidateXmlSource(std::string_view source) {
  size_t offset = 0;
  while (offset < source.size()) {
    // The decoder uses an int length internally. A four-byte window avoids narrowing even
    // when a caller allows inputs larger than INT_MAX, and preserves truncated EOF checks.
    const auto [codepoint, length] = Utf8::NextCodepoint(source.substr(offset, 4));
    const char* error = nullptr;
    if (codepoint == Utf8::kUnicodeReplacementCharacter && length == 1) {
      error = "Invalid UTF-8 sequence";
    } else if (!IsValidXmlCharacter(codepoint)) {
      error = "Invalid XML character";
    }
    if (error) {
      return ParseDiagnostic::Error(error, parser::LineOffsets(source).fileOffset(offset));
    }

    // Nonempty valid input consumes one complete scalar; encoded U+FFFD consumes three bytes.
    offset += static_cast<size_t>(length);
  }
  return std::nullopt;
}

/// Append a codepoint as a new string to the pieces vector.
std::optional<ParseDiagnostic> AppendUnicodeCharToNewString(std::uint64_t codepoint,
                                                            ChunkedString& chunkedString,
                                                            size_t offset) {
  // Validate the codepoint per XML specs.
  if (!IsValidXmlCharacter(codepoint)) {
    return ParseDiagnostic::Error("Invalid numeric character entity", FileOffset::Offset(offset));
  }

  // Allocate a new string, append UTF-8, and record its view.
  std::string str;
  Utf8::Append(static_cast<char32_t>(codepoint), std::back_inserter(str));
  chunkedString.append(RcString(str));
  return std::nullopt;
}

class XMLParserImpl {
private:
  XMLDocument document_;
  components::EntityDeclarationsContext& entityCtx_;

  /// The original string.
  const std::string_view str_;

  /// Remaining characters from \ref str_, potentially modified for entity resolution.
  ChunkedString remaining_;

  XMLParser::Options options_;
  DetectedInputEncoding detectedEncoding_ = DetectedInputEncoding::Utf8;
  std::optional<parser::LineOffsets> lineOffsets_;

  static constexpr uint64_t kTotalAllocatedNodesMultiplier = 3;

  static uint64_t SaturatingMul(uint64_t value, uint64_t multiplier) {
    if (multiplier == 0) {
      return 0;
    }
    if (value > std::numeric_limits<uint64_t>::max() / multiplier) {
      return std::numeric_limits<uint64_t>::max();
    }
    return value * multiplier;
  }

  const int maxEntityDepth_;
  const uint64_t maxEntitySubstitutions_;
  const uint64_t maxElements_;
  const uint64_t maxTotalAllocatedNodes_;
  const uint64_t maxAttributesPerElement_;
  const uint64_t maxTotalAttributes_;
  const uint64_t maxEntityDeclarations_;
  const uint64_t maxEntityDeclarationBytes_;
  const int maxNestingDepth_;
  uint64_t entitySubstitutionCount_ = 0;
  uint64_t elementCount_ = 0;
  uint64_t totalAllocatedNodes_ = 0;
  uint64_t totalAttributeCount_ = 0;
  uint64_t entityDeclarationCount_ = 0;
  uint64_t entityDeclarationBytes_ = 0;
  int nestingDepth_ = 0;
  bool sawRootElement_ = false;
  bool sawDoctype_ = false;
  ParseWarningSink* warningSink_ = nullptr;

public:
  explicit XMLParserImpl(std::string_view text, const XMLParser::Options& options,
                         DetectedInputEncoding detectedEncoding = DetectedInputEncoding::Utf8,
                         ParseWarningSink* warningSink = nullptr)
      : entityCtx_(document_.registry().ctx().emplace<components::EntityDeclarationsContext>()),
        str_(text),
        remaining_(text),
        options_(options),
        detectedEncoding_(detectedEncoding),
        maxEntityDepth_(options.maxEntityDepth),
        maxEntitySubstitutions_(options.maxEntitySubstitutions),
        maxElements_(options.maxElements),
        maxTotalAllocatedNodes_(SaturatingMul(options.maxElements, kTotalAllocatedNodesMultiplier)),
        maxAttributesPerElement_(options.maxAttributesPerElement),
        maxTotalAttributes_(options.maxTotalAttributes),
        maxEntityDeclarations_(options.maxEntityDeclarations),
        maxEntityDeclarationBytes_(options.maxEntityDeclarationBytes),
        maxNestingDepth_(options.maxNestingDepth),
        warningSink_(warningSink) {
    document_.setSource(std::string(text), options.maximumInputSize);
    auto& documentContext = document_.registry().ctx().get<components::XMLDocumentContext>();
    documentContext.maximumSourceEditTreeNodes = options.maxElements;
    documentContext.maximumSourceEditTreeDepth = options.maxNestingDepth;
    documentContext.maximumSourceEditTotalAttributes = options.maxTotalAttributes;
    const XMLParser::Options defaults;
    documentContext.sourceRequiresDocumentEntityParser =
        options.disableEntityTranslation || options.maxEntityDepth != defaults.maxEntityDepth ||
        options.maxEntitySubstitutions != defaults.maxEntitySubstitutions ||
        options.maxEntityDeclarations != defaults.maxEntityDeclarations ||
        options.maxEntityDeclarationBytes != defaults.maxEntityDeclarationBytes;
    documentContext.sourceParserOptions = std::make_shared<const XMLSourceParseOptions>(
        XMLSourceParseOptions{options, documentContext.sourceStoreHolder->store});
  }

  bool isWhitespace(char ch) const {
    // Whitespace is defined by multiple specs, but both match.
    //
    // - https://www.w3.org/TR/css-transforms-1/#svg-wsp
    //   Either a U+000A LINE FEED, U+000D CARRIAGE RETURN, U+0009 CHARACTER TABULATION, or U+0020
    //   SPACE.
    //
    // - https://www.w3.org/TR/xml/#NT-S
    //   S (white space) consists of one or more space (#x20) characters, carriage returns, line
    //   feeds, or tabs.
    //   S ::= (#x20 | #x9 | #xD | #xA)+

    return ch == '\t' || ch == ' ' || ch == '\n' || ch == '\r';
  }

  /**
   * Return the byte offset of \p sourceString within the original source text.
   *
   * This is deliberately cheap: it resolves a pointer difference and never computes line or
   * column numbers. Line information is only needed when a diagnostic is emitted, see \ref
   * resolveLineInfo.
   *
   * @param sourceString Cursor into the source text.
   * @param index Character index relative to the cursor.
   */
  FileOffset currentOffset(ChunkedString& sourceString, int index = 0) const {
    if (sourceString.empty()) {
      return FileOffset::Offset(str_.size());
    }

    // Attempt to grab a single-character substring from the provided sourceString.
    // This won't perform any new allocation; it's just a slice.
    ChunkedString oneChar = sourceString.substr(index, 1);

    // Convert that substring to a string_view.
    std::string_view oneCharView = oneChar.firstChunk();
    assert(!oneCharView.empty());

    // Check that the pointer is within [str_.data(), str_.data() + str_.size()).
    // If not, fallback to end of string.
    if (oneCharView.data() >= str_.data() && oneCharView.data() < str_.data() + str_.size()) {
      const size_t offset = static_cast<size_t>(oneCharView.data() - str_.data());
      return FileOffset::Offset(offset);

    } else {
      // Not actually pointing back into our original `str_`.
      return FileOffset::EndOfString();
    }
  }

  static constexpr size_t kMaxWarningEchoBytes = 128;

  static std::string TruncateForWarning(std::string_view text) {
    if (text.size() <= kMaxWarningEchoBytes) {
      return std::string(text);
    }
    std::string truncated(text.substr(0, kMaxWarningEchoBytes));
    truncated += "...";
    return truncated;
  }

  void addWarning(std::string_view reason, const FileOffset& offset) {
    if (warningSink_ != nullptr) {
      warningSink_->add(
          [&] { return ParseDiagnostic::Warning(RcString(reason), resolveLineInfo(offset)); });
    }
  }

  template <typename Factory>
  void addWarningLazy(Factory&& buildMessage, const FileOffset& offset) {
    if (warningSink_ != nullptr) {
      warningSink_->add([&] {
        return ParseDiagnostic::Warning(RcString(buildMessage()), resolveLineInfo(offset));
      });
    }
  }

  void addWarning(std::string_view reason) { addWarning(reason, currentOffset(remaining_)); }

  bool warningsActive() const {
    return warningSink_ != nullptr && warningSink_->isEnabled() &&
           !warningSink_->resourceLimitExceeded();
  }

  std::string_view rawSourceSlice(const FileOffset& start, const FileOffset& end) const {
    if (!start.offset.has_value() || !end.offset.has_value()) {
      return std::string_view();
    }
    const size_t startOff = *start.offset;
    const size_t endOff = *end.offset;
    if (endOff < startOff || endOff > str_.size()) {
      return std::string_view();
    }
    return str_.substr(startOff, endOff - startOff);
  }

  void checkPrefixedNamespaceDeclarationWarning(const ParsedAttribute& attribute) {
    const std::string_view name = attribute.name.name;
    const std::string_view value = attribute.value;
    if (value.empty()) {
      addWarningLazy(
          [&] {
            return "Prefixed namespace declaration '" +
                   TruncateForWarning(attribute.name.toString()) + "' cannot have an empty URI";
          },
          attribute.fullRange.start);
    } else if (name == "xml" && value != components::kXmlNamespaceUri) {
      addWarningLazy(
          [&] {
            return "Reserved prefix 'xml' cannot be bound to '" + TruncateForWarning(value) + "'";
          },
          attribute.fullRange.start);
    } else if (name == "xmlns") {
      addWarning("Reserved prefix 'xmlns' cannot be declared", attribute.fullRange.start);
    } else if (name != "xml" && value == components::kXmlNamespaceUri) {
      addWarningLazy(
          [&] {
            return "Prefix '" + TruncateForWarning(name) +
                   "' cannot be bound to the reserved 'xml' URI";
          },
          attribute.fullRange.start);
    } else if (value == components::kXmlnsNamespaceUri) {
      addWarningLazy(
          [&] {
            return "Prefix '" + TruncateForWarning(name) +
                   "' cannot be bound to the reserved 'xmlns' URI";
          },
          attribute.fullRange.start);
    }
  }

  void checkNamespaceDeclarationWarning(const ParsedAttribute& attribute) {
    if (!warningsActive()) {
      return;
    }
    const std::string_view prefix = attribute.name.namespacePrefix;
    if (prefix.empty() && attribute.name.name == "xmlns") {
      const std::string_view value = attribute.value;
      if (value == components::kXmlNamespaceUri || value == components::kXmlnsNamespaceUri) {
        addWarning("Default namespace cannot be bound to a reserved XML namespace URI",
                   attribute.fullRange.start);
      }
      return;
    }
    if (prefix == "xmlns") {
      checkPrefixedNamespaceDeclarationWarning(attribute);
    }
  }

  std::optional<ParseDiagnostic> parseTopLevelNode(const FileOffset& startOffset,
                                                   bool allowXmlDeclaration) {
    auto maybeNode = parseNode(startOffset, allowXmlDeclaration);
    if (maybeNode.hasError()) {
      return std::move(maybeNode.error());
    }
    if (maybeNode.result().has_value()) {
      if (maybeNode.result()->type() == XMLNode::Type::Element) {
        sawRootElement_ = true;
      }
      document_.root().appendChild(maybeNode.result().value());
    }
    return std::nullopt;
  }

  ParseResult<XMLDocument> parse() {
    if (str_.empty()) {
      return document_;
    }

    assert(!remaining_.empty() && "parse() already called");

    // Detect and skip the BOM, if it exists
    parseBOM();

    bool allowXmlDeclaration = true;

    // Parse top-level nodes
    while (true) {
      skipWhitespace(remaining_);
      if (remaining_.empty() || peek(remaining_) == '\0') {
        break;
      }

      const FileOffset startOffset = currentOffset(remaining_);

      if (tryConsume(remaining_, "<")) {
        auto err = parseTopLevelNode(startOffset, allowXmlDeclaration);
        allowXmlDeclaration = false;
        if (err) {
          return std::move(*err);
        }
      } else {
        // Try to parse PCData, but only accept if the first result is a node.
        auto maybeData = consumePCDataOnce();
        allowXmlDeclaration = false;
        if (maybeData.hasError()) {
          return std::move(maybeData.error());
        }

        if (!maybeData.result().empty()) {
          return createParseError("Expected '<' to start a node", startOffset);
        }

        // Try again to parse a node.
        continue;
      }
    }

    return document_;
  }

  /**
   * Used by GetAttributeLocation to re-parse just the attributes of a single element
   * starting at `<element`.
   *
   * Returns `std::nullopt` on any malformed input - historically this function
   * `UTILS_RELEASE_ASSERT`ed that the caller had previously parsed the same element
   * successfully, but the editor's structured-editing path needs to call this with
   * offsets derived from source text that may no longer be well-formed (the user is
   * actively typing). Rather than crash the editor, degrade gracefully: on any parse
   * failure return `std::nullopt` and let the caller fall back to its "attribute not
   * found" path.
   */
  std::optional<SourceRange> getElementAttributeLocation(const XMLQualifiedNameRef& name) {
    // We assume the caller has already consumed "<", so do it here.
    if (!tryConsume(remaining_, "<")) {
      return std::nullopt;
    }
    (void)tryConsume(remaining_, "?");  // XML declarations have attributes too.

    // Extract element name
    auto maybeName = consumeQualifiedName();
    if (maybeName.hasError()) {
      return std::nullopt;
    }

    // Skip whitespace between element name and attributes
    skipWhitespace(remaining_);

    // Now parse attributes until we reach `>` or `/>` or we run out
    while (true) {
      ParseResult<std::optional<ParsedAttribute>> maybeAttribute = parseNextAttribute();
      if (maybeAttribute.hasError()) {
        return std::nullopt;
      }

      skipWhitespace(remaining_);

      if (!maybeAttribute.result().has_value()) {
        break;
      }

      const ParsedAttribute& attribute = maybeAttribute.result().value();
      if (attribute.name == name) {
        // This range is relative to the element text this instance was constructed with, and the
        // caller shifts it back into the full document with FileOffset::addParentOffset, which
        // needs both sides to carry line information to combine them correctly.
        return SourceRange{resolveLineInfo(attribute.fullRange.start),
                           resolveLineInfo(attribute.fullRange.end)};
      }
    }

    return std::nullopt;
  }

  /// Used by \ref XMLParser::IsCompleteOpeningTag.
  bool isCompleteOpeningTag(const XMLQualifiedNameRef& tagName) {
    if (!tryConsume(remaining_, "<")) {
      return false;
    }
    const bool isDeclaration = tryConsume(remaining_, "?");

    const auto maybeName = consumeQualifiedName();
    if (maybeName.hasError() || maybeName.result() != tagName) {
      return false;
    }

    bool hasMoreAttributes = true;
    while (hasMoreAttributes) {
      skipWhitespace(remaining_);
      const ParseResult<std::optional<ParsedAttribute>> maybeAttribute = parseNextAttribute();
      if (maybeAttribute.hasError()) {
        return false;
      }
      hasMoreAttributes = maybeAttribute.result().has_value();
    }

    const bool isClosed = isDeclaration
                              ? tryConsume(remaining_, "?>")
                              : tryConsume(remaining_, "/>") || tryConsume(remaining_, ">");
    return isClosed && remaining_.empty();
  }

private:
  /// Line table for the source text, scanned on first use. A document that parses without
  /// emitting any diagnostic never pays for it.
  const parser::LineOffsets& lineOffsets() {
    if (!lineOffsets_) {
      lineOffsets_.emplace(str_);
    }

    return *lineOffsets_;
  }

  /**
   * Attach line and column information to a byte offset.
   *
   * Offsets recorded on the parsed tree stay as plain byte offsets, since resolving line and
   * column numbers for every node and attribute costs more than the whole rest of the parse for
   * documents that never emit a diagnostic. Call this at the point a diagnostic is created.
   *
   * @param offset Byte offset to resolve, or an unresolved offset which is returned unchanged.
   */
  FileOffset resolveLineInfo(FileOffset offset) {
    if (!offset.offset) {
      return offset;
    }

    return lineOffsets().fileOffset(offset.offset.value());
  }

  ParseDiagnostic createParseError(std::string_view reason,
                                   std::optional<FileOffset> location = std::nullopt) {
    return ParseDiagnostic::Error(RcString(reason),
                                  resolveLineInfo(location.value_or(currentOffset(remaining_))));
  }

  [[nodiscard]] std::optional<ParseDiagnostic> recordEntitySubstitution(
      const FileOffset& entityOffset) {
    if (entitySubstitutionCount_ >= maxEntitySubstitutions_) {
      return createParseError("Entity substitution limit exceeded", entityOffset);
    }

    ++entitySubstitutionCount_;
    return std::nullopt;
  }

  /**
   * Insert a decoded unicode character, an integer in the range [0, 0x10FFFF], and inserts Utf8
   * codepoints into the \c it output iterator.
   *
   * @param ch Unicode character to insert, in the range [0, 0x10FFFF].
   * @param it Output iterator to insert UTF-8 codepoints.
   * @return An error if the character is invalid, or \c std::nullopt if the character was
   * inserted
   */
  template <std::output_iterator<char> OutputIterator>
  [[nodiscard]] std::optional<ParseDiagnostic> insertUtf8(char32_t ch, OutputIterator it) {
    // Reject bad codepoints as defined by https://www.w3.org/TR/xml/#NT-Char
    if (UTILS_PREDICT_FALSE(!IsValidXmlCharacter(ch))) {
      return createParseError("Invalid numeric character entity");
    }

    Utf8::Append(ch, it);
    return std::nullopt;
  }

  /**
   * Character reader for a scanning loop over a ChunkedString.
   *
   * ChunkedString::operator[] has to find the chunk holding the requested position and unwrap a
   * variant to reach its bytes, which a loop pays for on every character. A string that is still
   * one chunk - the usual case, since extra chunks only appear once entity expansion has spliced
   * content together - is read straight out of a view hoisted at construction.
   *
   * The reader must not outlive the string it was built from, and the string must not be modified
   * while the reader is in use.
   */
  class CharScanner {
  public:
    /**
     * Construct a reader over \p source.
     *
     * @param source String to read from; must outlive this reader and must not be modified while
     *   the reader is in use.
     */
    explicit CharScanner(const ChunkedString& source UTILS_LIFETIME_BOUND)
        : contiguous_(source.singleChunkView()), source_(source) {}

    /**
     * Return the character at \p pos.
     *
     * @param pos Position of the character to read; behavior is undefined if out of range.
     */
    char operator[](size_t pos) const {
      return contiguous_.has_value() ? (*contiguous_)[pos] : source_[pos];
    }

  private:
    std::optional<std::string_view> contiguous_;
    const ChunkedString& source_;
  };

  /// Skip whitespace characters
  void skipWhitespace(ChunkedString& sourceString) {
    size_t skipCount = 0;
    const size_t len = sourceString.size();

    {
      const CharScanner chars(sourceString);
      while (skipCount < len && isWhitespace(chars[skipCount])) {
        ++skipCount;
      }
    }

    sourceString.remove_prefix(skipCount);
  }

  /// Consume and return a substring while a predicate evaluates to true
  template <class MatchPredicate>
  static ChunkedString consumeMatching(ChunkedString& sourceString) {
    size_t i = 0;
    const size_t len = sourceString.size();

    {
      const CharScanner chars(sourceString);
      while (i < len && MatchPredicate::test(chars[i])) {
        ++i;
      }
    }

    const ChunkedString result = sourceString.substr(0, i);
    sourceString.remove_prefix(i);
    return result;
  }

  /**
   * Decode a UTF-8 codepoint from a ChunkedString starting at position \p pos.
   *
   * @param sourceString The source string.
   * @param pos The byte position to start decoding from.
   * @return A tuple of (codepoint, byte_length). Returns (replacementChar, 1) on invalid UTF-8.
   */
  static std::tuple<char32_t, int> decodeCodepointAt(const ChunkedString& sourceString,
                                                     size_t pos) {
    const char leadingByte = sourceString[pos];
    const int seqLen = Utf8::SequenceLength(leadingByte);
    if (seqLen == 0 || pos + seqLen > sourceString.size()) {
      return {Utf8::kUnicodeReplacementCharacter, 1};
    }

    // Validate continuation bytes and decode
    char32_t codepoint = 0;
    switch (seqLen) {
      case 1: codepoint = static_cast<uint8_t>(leadingByte); break;
      case 2:
        if ((sourceString[pos + 1] & 0b11000000) != 0b10000000) {
          return {Utf8::kUnicodeReplacementCharacter, 1};
        }
        codepoint = ((static_cast<uint8_t>(leadingByte) & 0b00011111) << 6) |
                    (static_cast<uint8_t>(sourceString[pos + 1]) & 0b00111111);
        if (codepoint < 0x80) {
          return {Utf8::kUnicodeReplacementCharacter, 1};  // Overlong
        }
        break;
      case 3:
        for (int j = 1; j < 3; ++j) {
          if ((sourceString[pos + j] & 0b11000000) != 0b10000000) {
            return {Utf8::kUnicodeReplacementCharacter, 1};
          }
        }
        codepoint = ((static_cast<uint8_t>(leadingByte) & 0b00001111) << 12) |
                    ((static_cast<uint8_t>(sourceString[pos + 1]) & 0b00111111) << 6) |
                    (static_cast<uint8_t>(sourceString[pos + 2]) & 0b00111111);
        if (codepoint < 0x800) {
          return {Utf8::kUnicodeReplacementCharacter, 1};  // Overlong
        }
        break;
      case 4:
        for (int j = 1; j < 4; ++j) {
          if ((sourceString[pos + j] & 0b11000000) != 0b10000000) {
            return {Utf8::kUnicodeReplacementCharacter, 1};
          }
        }
        codepoint = ((static_cast<uint8_t>(leadingByte) & 0b00000111) << 18) |
                    ((static_cast<uint8_t>(sourceString[pos + 1]) & 0b00111111) << 12) |
                    ((static_cast<uint8_t>(sourceString[pos + 2]) & 0b00111111) << 6) |
                    (static_cast<uint8_t>(sourceString[pos + 3]) & 0b00111111);
        if (codepoint < 0x10000) {
          return {Utf8::kUnicodeReplacementCharacter, 1};  // Overlong
        }
        break;
      default: return {Utf8::kUnicodeReplacementCharacter, 1};
    }

    if (!Utf8::IsValidCodepoint(codepoint)) {
      return {Utf8::kUnicodeReplacementCharacter, 1};
    }

    return {codepoint, seqLen};
  }

  /**
   * Consume an XML Name token per XML 1.0 productions [4], [4a], [5], excluding ':'.
   * The colon is excluded so that namespace prefix parsing can handle it separately.
   *
   * Name ::= NameStartChar (NameChar)*
   *
   * @param sourceString The input to consume from.
   * @return The consumed name substring (empty if the first character is not a NameStartChar).
   */
  static ChunkedString consumeName(ChunkedString& sourceString) {
    const size_t len = sourceString.size();
    if (len == 0) {
      return sourceString.substr(0, 0);
    }

    size_t i = 0;

    // Scoped so the reader is gone before sourceString is modified below.
    {
      const CharScanner chars(sourceString);

      // Check NameStartChar (first character)
      {
        const char firstByte = chars[0];
        const uint8_t ub = static_cast<uint8_t>(firstByte);
        if (ub < 0x80) {
          // ASCII fast path
          if (!IsAsciiNameStartCharNoColon(firstByte)) {
            return sourceString.substr(0, 0);
          }
          i = 1;
        } else {
          // Multi-byte UTF-8
          auto [codepoint, seqLen] = decodeCodepointAt(sourceString, 0);
          // ':' is handled by the caller, so use IsNameStartChar but skip the ':' case
          // (IsNameStartChar includes ':', but we exclude it here since it's ASCII and handled
          // above)
          if (!IsNameStartChar(codepoint)) {
            return sourceString.substr(0, 0);
          }
          i = seqLen;
        }
      }

      // Consume NameChar* (subsequent characters)
      while (i < len) {
        const char byte = chars[i];
        const uint8_t ub = static_cast<uint8_t>(byte);
        if (ub < 0x80) {
          // ASCII fast path
          if (!IsAsciiNameCharNoColon(byte)) {
            break;
          }
          ++i;
        } else {
          // Multi-byte UTF-8
          auto [codepoint, seqLen] = decodeCodepointAt(sourceString, i);
          if (!IsNameChar(codepoint)) {
            break;
          }
          i += seqLen;
        }
      }
    }

    const ChunkedString result = sourceString.substr(0, i);
    sourceString.remove_prefix(i);
    return result;
  }

  /**
   * Consume an XML Name token that may include ':' (used for PI target names).
   * Unlike consumeName(), this allows ':' as both NameStartChar and NameChar per the XML spec.
   */
  static ChunkedString consumeNameAllowColon(ChunkedString& sourceString) {
    const size_t len = sourceString.size();
    if (len == 0) {
      return sourceString.substr(0, 0);
    }

    size_t i = 0;

    // Scoped so the reader is gone before sourceString is modified below.
    {
      const CharScanner chars(sourceString);

      // Check NameStartChar (first character), including ':'
      {
        const char firstByte = chars[0];
        const uint8_t ub = static_cast<uint8_t>(firstByte);
        if (ub < 0x80) {
          if (!IsAsciiNameStartCharNoColon(firstByte) && firstByte != ':') {
            return sourceString.substr(0, 0);
          }
          i = 1;
        } else {
          auto [codepoint, seqLen] = decodeCodepointAt(sourceString, 0);
          if (!IsNameStartChar(codepoint)) {
            return sourceString.substr(0, 0);
          }
          i = seqLen;
        }
      }

      // Consume NameChar* (subsequent characters), including ':'
      while (i < len) {
        const char byte = chars[i];
        const uint8_t ub = static_cast<uint8_t>(byte);
        if (ub < 0x80) {
          if (!IsAsciiNameCharNoColon(byte) && byte != ':') {
            break;
          }
          ++i;
        } else {
          auto [codepoint, seqLen] = decodeCodepointAt(sourceString, i);
          if (!IsNameChar(codepoint)) {
            break;
          }
          i += seqLen;
        }
      }
    }

    const ChunkedString result = sourceString.substr(0, i);
    sourceString.remove_prefix(i);
    return result;
  }

  /**
   * Attempt to parse a built-in or numeric entity. If we successfully parse one, we append the
   * decoded text (e.g. "<") to `out` and return true. Otherwise, we return false.
   *
   * @param sourceString The input string to parse.
   * @param out The output string to append the decoded text to.
   * @return true if we successfully parsed a built-in or numeric entity, false otherwise.
   */
  ParseResult<bool> tryParseBuiltInOrNumericEntity(const FileOffset& entityOffset,
                                                   ChunkedString& sourceString,
                                                   ChunkedString& out) {
    using std::string_view_literals::operator""sv;
    using parser::IntegerParser;

    // Try built-in first
    if (tryConsume(sourceString, "&amp;")) {
      out.append("&"sv);
      return true;
    } else if (tryConsume(sourceString, "&apos;")) {
      out.append("'"sv);
      return true;
    } else if (tryConsume(sourceString, "&quot;")) {
      out.append("\""sv);
      return true;
    } else if (tryConsume(sourceString, "&lt;")) {
      out.append("<"sv);
      return true;
    } else if (tryConsume(sourceString, "&gt;")) {
      out.append(">"sv);
      return true;
    }
    // Then numeric entities: '&#' prefix
    else if (tryConsume(sourceString, "&#")) {
      const bool hex = tryConsume(sourceString, "x");
      const FileOffset digitsOffset = currentOffset(sourceString);

      // Grab all digits
      const RcString digits = consumeMatching<DigitsPredicate>(sourceString).toSingleRcString();
      if (digits.empty()) {
        return ParseDiagnostic::Error("Invalid numeric entity syntax (missing digits)",
                                      resolveLineInfo(entityOffset));
      }

      auto parseRes = hex ? IntegerParser::ParseHex(digits) : IntegerParser::Parse(digits);
      if (parseRes.hasError()) {
        ParseDiagnostic err = parseRes.error();
        if (digitsOffset.offset) {
          const FileOffset parentOffset = resolveLineInfo(digitsOffset);
          err.range.start = err.range.start.addParentOffset(parentOffset);
          err.range.end = err.range.end.addParentOffset(parentOffset);
        } else {
          // For recursive entity expansions, source information is lost.
          // TODO: Find a way to retain this information.
          err.range.start.offset = std::nullopt;
          err.range.end.offset = std::nullopt;
        }
        return err;
      }

      const size_t codepoint = parseRes.result().number;

      // We must see a trailing ';'
      if (!tryConsume(sourceString, ";")) {
        return ParseDiagnostic::Error("Numeric character entity missing closing ';'",
                                      resolveLineInfo(currentOffset(sourceString)));
      }

      // Validate and append
      if (auto maybeErr =
              AppendUnicodeCharToNewString(codepoint, out, entityOffset.offset.value_or(0))) {
        return maybeErr.value();
      }

      return true;
    }

    return false;  // Not a built-in or numeric entity
  }

  struct EntityExpansionState {
    size_t previousPrependRemaining = 0;
    size_t totalPrependRemaining = 0;
    size_t expandedCustomEntityBytes = 0;
    int depth = 0;

    void consumeVerbatim(size_t consumedBytes) {
      const size_t consumedFromTotalPrepend = Min(totalPrependRemaining, consumedBytes);
      expandedCustomEntityBytes += consumedFromTotalPrepend;
      totalPrependRemaining -= consumedFromTotalPrepend;
      previousPrependRemaining -= Min(previousPrependRemaining, consumedBytes);
    }

    void consumeTransformed(size_t consumedBytes, size_t emittedBytes) {
      const size_t consumedFromTotalPrepend = Min(totalPrependRemaining, consumedBytes);
      if (consumedFromTotalPrepend > 0) {
        expandedCustomEntityBytes += emittedBytes;
        totalPrependRemaining -= consumedFromTotalPrepend;
      }
      previousPrependRemaining -= Min(previousPrependRemaining, consumedBytes);
    }

    [[nodiscard]] bool exceedsResolutionLimit(size_t consumedBytes, size_t replacementBytes) const {
      const size_t remainingPrependAfterConsume =
          totalPrependRemaining - Min(totalPrependRemaining, consumedBytes);
      if (expandedCustomEntityBytes >= kMaxEntityResolutionLength) {
        return true;
      }
      const size_t remainingBudget = kMaxEntityResolutionLength - expandedCustomEntityBytes;
      if (remainingPrependAfterConsume >= remainingBudget) {
        return true;
      }
      return replacementBytes >= remainingBudget - remainingPrependAfterConsume;
    }
  };

  /// Matches one XML NameStartChar or NameChar (excluding ':') at \p pos, returning its UTF-8
  /// byte length if matched or 0 otherwise.
  static size_t matchEntityNameChar(const ChunkedString& sourceString, size_t pos,
                                    bool isStartChar) {
    const uint8_t byte = static_cast<uint8_t>(sourceString[pos]);
    if (byte < 0x80) {
      const char ch = static_cast<char>(byte);
      const bool ok = isStartChar ? IsAsciiNameStartCharNoColon(ch) : IsAsciiNameCharNoColon(ch);
      return ok ? 1 : 0;
    }

    auto [codepoint, seqLen] = decodeCodepointAt(sourceString, pos);
    const bool ok = isStartChar ? IsNameStartChar(codepoint) : IsNameChar(codepoint);
    return ok ? seqLen : 0;
  }

  /// Scans an entity name starting at index 1 of \p sourceString (after '&' or '%') and returns
  /// the index of the terminating ';' if well-formed, or std::nullopt otherwise.
  static std::optional<size_t> findCustomEntityEnd(const ChunkedString& sourceString) {
    size_t entPos = 1;
    if (entPos >= sourceString.size() || sourceString[entPos] == ';') {
      return std::nullopt;
    }

    const size_t startLen = matchEntityNameChar(sourceString, entPos, /*isStartChar=*/true);
    if (startLen == 0) {
      return std::nullopt;
    }
    entPos += startLen;

    while (entPos < sourceString.size() && sourceString[entPos] != ';') {
      const size_t charLen = matchEntityNameChar(sourceString, entPos, /*isStartChar=*/false);
      if (charLen == 0) {
        break;
      }
      entPos += charLen;
    }

    if (entPos >= sourceString.size() || sourceString[entPos] != ';') {
      return std::nullopt;
    }
    return entPos;
  }

  static void emitLiteralEntity(ChunkedString& sourceString, ChunkedString& decodedText,
                                size_t length, EntityExpansionState& state) {
    decodedText.append(sourceString.substr(0, length));
    sourceString.remove_prefix(length);
    state.consumeVerbatim(length);
  }

  [[nodiscard]] std::optional<ParseDiagnostic> expandCustomEntityAtCursor(
      components::EntityType type, std::string_view entityPrefix, const FileOffset& entityOffset,
      ChunkedString& sourceString, ChunkedString& decodedText, EntityExpansionState& state) {
    const std::optional<size_t> maybeEnd = findCustomEntityEnd(sourceString);
    if (!maybeEnd) {
      // Not well-formed => treat '&' or '%' literally
      addWarning(entityPrefix == "&" ? "Malformed entity reference starting with '&'"
                                     : "Malformed parameter entity reference starting with '%'",
                 entityOffset);
      sourceString.remove_prefix(1);
      state.consumeVerbatim(1);
      decodedText.append(entityPrefix);
      return std::nullopt;
    }

    const size_t entPos = *maybeEnd;
    const RcString entityNameStr = sourceString.substr(1, entPos - 1).toSingleRcString();
    auto decl = entityCtx_.getEntityDeclaration(type, entityNameStr);
    if (!decl) {
      // Unknown entity => not supported => literal
      addWarningLazy(
          [&] {
            return "Undeclared entity reference '" + std::string(entityPrefix) +
                   TruncateForWarning(entityNameStr) + ";'";
          },
          entityOffset);
      emitLiteralEntity(sourceString, decodedText, entPos + 1, state);
      return std::nullopt;
    }
    if (decl->second) {
      // External entity => never fetched => literal
      addWarningLazy(
          [&] {
            return "External entity reference '" + std::string(entityPrefix) +
                   TruncateForWarning(entityNameStr) + ";' is not fetched";
          },
          entityOffset);
      emitLiteralEntity(sourceString, decodedText, entPos + 1, state);
      return std::nullopt;
    }

    int newDepth = state.depth;
    if (state.previousPrependRemaining > 0) {
      ++newDepth;
    } else if (newDepth > 0) {
      --newDepth;
    }

    if (newDepth >= maxEntityDepth_) {
      addWarningLazy(
          [&] {
            return "Entity expansion depth limit exceeded for '" + std::string(entityPrefix) +
                   TruncateForWarning(entityNameStr) + ";'";
          },
          entityOffset);
      emitLiteralEntity(sourceString, decodedText, entPos + 1, state);
      return std::nullopt;
    }

    if (auto maybeErr = recordEntitySubstitution(entityOffset)) {
      return maybeErr;
    }

    state.depth = newDepth;
    if (state.exceedsResolutionLimit(entPos + 1, decl->first.size())) {
      // Detect too long => literal
      addWarningLazy(
          [&] {
            return "Entity expansion size limit exceeded for '" + std::string(entityPrefix) +
                   TruncateForWarning(entityNameStr) + ";'";
          },
          entityOffset);
      emitLiteralEntity(sourceString, decodedText, entPos + 1, state);
      return std::nullopt;
    }

    const size_t remainingPrependAfterConsume =
        state.totalPrependRemaining - Min(state.totalPrependRemaining, entPos + 1);
    sourceString.remove_prefix(entPos + 1);  // Remove '&name;' or '%name;'
    sourceString.prepend(decl->first);       // If e.g. <rect />
    state.previousPrependRemaining = decl->first.size();
    state.totalPrependRemaining = remainingPrependAfterConsume + decl->first.size();
    return std::nullopt;
  }

  template <typename MatchPredicate, typename MatchPredicateNoEntity>
  ParseResult<ChunkedString> consumeAndExpandEntities(components::EntityType type,
                                                      ChunkedString& sourceString) {
    using std::string_view_literals::operator""sv;

    // Fast path if translation is disabled.
    if (UTILS_PREDICT_FALSE(options_.disableEntityTranslation)) {
      // Just read raw text until the first disallowed character
      return consumeMatching<MatchPredicate>(sourceString);
    }

    const std::string_view kEntityPrefix = type == components::EntityType::General ? "&"sv : "%"sv;
    ChunkedString decodedText;
    EntityExpansionState state;

    while (!sourceString.empty()) {
      // 1. Read as much raw text as possible until (no '&'/'%' or quote)
      ChunkedString rawChunk = consumeMatching<MatchPredicateNoEntity>(sourceString);
      if (!rawChunk.empty()) {
        decodedText.append(rawChunk);
        state.consumeVerbatim(rawChunk.size());
      }

      // If we're at end-of-input or the predicate no longer matches (either a '<' or quote),
      // nothing more to decode
      const std::optional<char> nextChar = peek(sourceString);
      if (!nextChar || !MatchPredicate::test(nextChar.value())) {
        break;
      }

      // Otherwise, next char must be the expected entity prefix, '&' or '%'.
      assert(nextChar == kEntityPrefix[0]);
      const FileOffset entityOffset = currentOffset(sourceString);

      // 2. Try built-in or numeric
      const size_t sizeBeforeBuiltIn = sourceString.size();
      const size_t decodedSizeBeforeBuiltIn = decodedText.size();
      auto parseResult = tryParseBuiltInOrNumericEntity(entityOffset, sourceString, decodedText);
      if (parseResult.hasError()) {
        return parseResult.error();
      }

      if (parseResult.result()) {
        // Predefined and numeric character references cannot amplify input (XML 1.0 section 4.4)
        // and do not count toward maxEntitySubstitutions_.
        state.consumeTransformed(sizeBeforeBuiltIn - sourceString.size(),
                                 decodedText.size() - decodedSizeBeforeBuiltIn);
        continue;
      }

      // 3. If it's not built-in or numeric => custom entity => expand
      if (auto maybeErr = expandCustomEntityAtCursor(type, kEntityPrefix, entityOffset,
                                                     sourceString, decodedText, state)) {
        return std::move(maybeErr.value());
      }
    }

    return decodedText;
  }

  ParseResult<ChunkedString> consumePCDataOnce() {
    return consumeAndExpandEntities<TextPredicate, TextNoEntityPredicate>(
        components::EntityType::General, remaining_);
  }

  template <char Quote>
  ParseResult<ChunkedString> consumeAttributeExpandEntities() {
    return consumeAndExpandEntities<QuotedStringPredicate<Quote>,
                                    QuotedStringNoEntityPredicate<Quote>>(
        components::EntityType::General, remaining_);
  }

  bool tryConsume(ChunkedString& sourceString, std::string_view token) {
    if (sourceString.starts_with(token)) {
      sourceString.remove_prefix(token.size());
      return true;
    }

    return false;
  }

  [[nodiscard]] std::optional<char> peek(ChunkedString& sourceString) {
    if (sourceString.empty()) {
      return std::nullopt;
    }

    return sourceString[0];
  };

  // Parse UTF-8 BOM only for native UTF-8 inputs; UTF-16 BOMs are already consumed during
  // transcoding so a second U+FEFF is not silently swallowed.
  void parseBOM() {
    if (detectedEncoding_ == DetectedInputEncoding::Utf8) {
      (void)tryConsume(remaining_, "\xEF\xBB\xBF");  // Skip utf-8 bom
    }
  }

  /**
   * Consume text until given substring is found and removed.
   *
   * For example:
   *   "abc-->123".consumeAndConsume("-->") -> "abc", where remaining_ = "123"
   *
   * If the substring is not found, returns \c std::nullopt and \ref remaining_ is left unchanged.
   *
   * @param substr Substring to search for.
   * @return The text before the substring, or \c std::nullopt if the substring was not found.
   */
  std::optional<ChunkedString> consumeContentsUntilEndString(std::string_view endString) {
    auto it = remaining_.find(endString);
    if (it == std::string_view::npos) {
      return std::nullopt;
    }

    ChunkedString result = remaining_.substr(0, it);
    remaining_.remove_prefix(it + endString.size());
    return result;
  }

  /// Parse XML declaration (<?xml...)
  ParseResult<XMLNode> parseXMLDeclaration(FileOffset startOffset) {
    if (auto maybeError = countTreeNode(startOffset)) {
      return std::move(maybeError.value());
    }
    // Create declaration
    XMLNode declaration = XMLNode::CreateXMLDeclarationNode(document_);
    declaration.setSourceStartOffset(startOffset);

    // Skip whitespace before attributes or ?>
    skipWhitespace(remaining_);

    // Parse declaration attributes
    if (auto maybeError = parseNodeAttributes(declaration)) {
      return std::move(maybeError.value());
    }

    if (const auto encoding = declaration.getAttribute("encoding");
        encoding && !IsCompatibleDeclaredEncoding(detectedEncoding_, *encoding)) {
      return createParseError(
          "Unsupported XML encoding; transcode input to UTF-8 and update or "
          "remove the encoding declaration",
          startOffset);
    }

    // Skip ?>
    if (!tryConsume(remaining_, "?>")) {
      return createParseError("XML declaration missing closing '?>'");
    }

    const FileOffset endOffset = currentOffset(remaining_);
    declaration.setSourceEndOffset(endOffset);
    declaration.setOpeningTagLocation(SourceRange{startOffset, endOffset});
    return declaration;
  }

  RcString materializeCommentBody(const ChunkedString& commentStr) const {
    return (warningsActive() || options_.parseComments) ? commentStr.toSingleRcString()
                                                        : RcString();
  }

  void warnIfCommentContainsDoubleHyphen(std::string_view commentView,
                                         const FileOffset& startOffset) {
    if (!warningsActive()) {
      return;
    }
    if (commentView.find("--") != std::string_view::npos || commentView.ends_with('-')) {
      addWarning("Comment contains '--'", startOffset);
    }
  }

  // Parse XML comment (<!--...)
  ParseResult<std::optional<XMLNode>> parseComment(FileOffset startOffset) {
    const FileOffset valueStartOffset = currentOffset(remaining_);
    const auto maybeComment = consumeContentsUntilEndString("-->");
    if (!maybeComment) {
      return createParseError("Comment node does not end with '-->'");
    }

    const RcString commentBody = materializeCommentBody(maybeComment.value());
    warnIfCommentContainsDoubleHyphen(commentBody, startOffset);

    // If Comment nodes are enabled
    if (options_.parseComments) {
      if (auto maybeError = countTreeNode(startOffset)) {
        return std::move(maybeError.value());
      }
      XMLNode commentNode = XMLNode::CreateCommentNode(document_, commentBody);
      commentNode.setSourceStartOffset(startOffset);
      const FileOffset endOffset = currentOffset(remaining_);
      commentNode.setSourceEndOffset(endOffset);
      if (std::optional<SourceRange> openingRange = MakeTrimmedRange(startOffset, endOffset, 0, 3);
          openingRange.has_value() && openingRange->start.offset.has_value() &&
          openingRange->end.offset.has_value() &&
          *openingRange->end.offset >= *openingRange->start.offset + 4) {
        commentNode.setOpeningTagLocation(SourceRange{
            openingRange->start,
            FileOffset::Offset(*openingRange->start.offset + 4),
        });
      }
      if (std::optional<SourceRange> closingRange = MakeTrimmedRange(startOffset, endOffset, 4, 0);
          closingRange.has_value() && closingRange->end.offset.has_value() &&
          *closingRange->end.offset >= 3) {
        commentNode.setClosingTagLocation(SourceRange{
            FileOffset::Offset(*closingRange->end.offset - 3),
            closingRange->end,
        });
      }
      if (std::optional<SourceRange> valueRange =
              MakeTrimmedRange(valueStartOffset, endOffset, 0, 3)) {
        commentNode.setValueLocation(*valueRange);
      }
      return std::make_optional(commentNode);
    } else {
      return std::optional<XMLNode>(std::nullopt);
    }
  }

  /**
   * Quote character still open after \p ch while scanning a DOCTYPE, given \p quote before it.
   *
   * @param quote Quote character currently open, or '\\0' outside a literal.
   * @param ch Character just scanned.
   * @return The quote character still open after \p ch, or '\\0' outside a literal.
   */
  static char NextDoctypeLiteralQuote(char quote, char ch) {
    if (quote != '\0') {
      return ch == quote ? '\0' : quote;
    }
    return (ch == '"' || ch == '\'') ? ch : '\0';
  }

  /**
   * Parse DOCTYPE, e.g. `<!DOCTYPE root [ ... ]>`
   *
   * We store the entire doctype text in the node's value(), but also
   * detect `<!ENTITY>` declarations in the internal subset and record them.
   */
  ParseResult<std::optional<XMLNode>> parseDoctype(FileOffset startOffset) {
    const FileOffset valueStartOffset = currentOffset(remaining_);

    // We read until the first '>' at nesting level 0, while also handling the internal subset
    // `[...]`
    int bracketLevel = 0;
    bool foundEnd = false;
    bool inInternalSubset = false;

    size_t i = 0;
    // Quote state tracked only to decide whether a '[' opens the internal subset for the
    // document-level flag below. A '[' inside a quoted external identifier, as in
    // `<!DOCTYPE svg SYSTEM "schema[v2].dtd">`, declares nothing.
    char literalQuote = '\0';
    const CharScanner chars(remaining_);  // remaining_ is only read, never modified, in this loop.
    while (i < remaining_.size()) {
      char c = chars[i];
      if (c == '\0') {
        return createParseError("Unexpected end of data, found embedded null character");
      }
      literalQuote = NextDoctypeLiteralQuote(literalQuote, c);
      if (c == '[') {
        bracketLevel++;
        inInternalSubset = true;
        // Only an unquoted '[' opens the internal subset. Recorded even when `parseDoctype` is
        // off: the declarations are resolved and expanded either way, so consumers that
        // reproduce the document from the tree must know. Accumulated with `|=` so a later
        // quoted bracket cannot clear a subset already seen.
        document_.registry()
            .ctx()
            .get<components::XMLDocumentContext>()
            .declaredDoctypeInternalSubset |= (literalQuote == '\0');
      } else if (c == ']') {
        bracketLevel--;
        if (bracketLevel < 0) {
          bracketLevel = 0;  // Malformed but we won't crash
        }
        if (bracketLevel == 0) {
          inInternalSubset = false;
        }
      } else if (c == '>' && bracketLevel == 0) {
        // Doctype ends here
        foundEnd = true;
        break;
      } else if (options_.parseCustomEntities && inInternalSubset && i + 8 < remaining_.size() &&
                 remaining_.substr(i, 8) == std::string_view("<!ENTITY")) {
        // Find the matching '>' that is not inside quotes
        const size_t closePos = FindEntityDeclEnd(remaining_, i + 8);
        if (closePos == std::string_view::npos) {
          return createParseError("Unterminated <!ENTITY declaration in DOCTYPE");
        }

        // Grab the entire substring <!...>
        ChunkedString entityDecl = remaining_.substr(i, closePos - i + 1);

        if (auto maybeErr = parseEntityDeclInDoctype(entityDecl)) {
          return maybeErr.value();
        }

        // Advance i to the '>' so the outer for-loop can continue
        i = closePos;
      }

      i++;
    }

    if (!foundEnd) {
      if (inInternalSubset) {
        return createParseError("Doctype node missing closing ']'");
      } else {
        return createParseError("Doctype node missing closing '>'");
      }
    }

    // The substring includes everything up to `i`
    ChunkedString doctypeStr = remaining_.substr(0, i);
    remaining_.remove_prefix(i + 1);  // consume the '>' as well

    if (options_.parseDoctype) {
      if (auto maybeError = countTreeNode(startOffset)) {
        return std::move(maybeError.value());
      }
      XMLNode docNode = XMLNode::CreateDocTypeNode(document_, doctypeStr.toSingleRcString());
      docNode.setSourceStartOffset(startOffset);
      const FileOffset endOffset = currentOffset(remaining_);
      docNode.setSourceEndOffset(endOffset);
      docNode.setOpeningTagLocation(SourceRange{startOffset, endOffset});
      if (std::optional<SourceRange> valueRange =
              MakeTrimmedRange(valueStartOffset, endOffset, 0, 1)) {
        docNode.setValueLocation(*valueRange);
      }
      return std::optional<XMLNode>(docNode);
    } else {
      return std::optional<XMLNode>(std::nullopt);
    }
  }

  // Parse PI nodes, e.g. `<?php ... ?>`
  ParseResult<std::optional<XMLNode>> parseProcessingInstructions(FileOffset startOffset) {
    // Extract PI target name (PI targets are full Names, which include ':')
    const ChunkedString piName = consumeNameAllowColon(remaining_);
    if (piName.empty()) {
      return createParseError("PI target does not begin with a name, e.g. '<?tag'");
    }

    if (isReservedXmlTarget(piName)) {
      return createParseError("Reserved PI target 'xml' is not allowed", startOffset);
    }

    // Skip whitespace after the PI name.
    skipWhitespace(remaining_);
    const FileOffset valueStartOffset = currentOffset(remaining_);

    // Consume contents until finding a '?>'
    const auto maybePiValue = consumeContentsUntilEndString("?>");
    if (!maybePiValue) {
      return createParseError("PI node does not end with '?>'");
    }

    const ChunkedString& piValue = maybePiValue.value();

    if (options_.parseProcessingInstructions) {
      if (auto maybeError = countTreeNode(startOffset)) {
        return std::move(maybeError.value());
      }
      XMLNode pi = XMLNode::CreateProcessingInstructionNode(document_, piName.toSingleRcString(),
                                                            piValue.toSingleRcString());
      pi.setSourceStartOffset(startOffset);
      const FileOffset endOffset = currentOffset(remaining_);
      pi.setSourceEndOffset(endOffset);
      pi.setOpeningTagLocation(SourceRange{startOffset, endOffset});
      if (std::optional<SourceRange> valueRange =
              MakeTrimmedRange(valueStartOffset, endOffset, 0, 2)) {
        pi.setValueLocation(*valueRange);
      }
      return std::make_optional(pi);
    } else {
      return std::optional<XMLNode>(std::nullopt);
    }
  }

  bool isWhitespaceOnly(const ChunkedString& str) const {
    const CharScanner chars(str);
    const size_t len = str.size();
    for (size_t i = 0; i < len; ++i) {
      if (!isWhitespace(chars[i])) {
        return false;
      }
    }
    return true;
  }

  /**
   * Read raw text (PCDATA) until `<` or `\0`
   */
  std::optional<ParseDiagnostic> parseAndAppendData(XMLNode& node) {
    const FileOffset startOffset = currentOffset(remaining_);

    // Expand all entities in the current text chunk
    auto maybeData = consumePCDataOnce();
    if (maybeData.hasError()) {
      return maybeData.error();
    }

    ChunkedString& dataStr = maybeData.result();

    if (!dataStr.empty()) {
      if (!isWhitespaceOnly(dataStr)) {
        if (auto maybeError = countTreeNode(startOffset)) {
          return maybeError;
        }
      } else if (auto maybeError = countWhitespaceDataNode(startOffset)) {
        return maybeError;
      }

      const RcString dataStrAllocated = dataStr.toSingleRcString();
      const FileOffset endOffset = currentOffset(remaining_);
      if (warningsActive() &&
          rawSourceSlice(startOffset, endOffset).find("]]>") != std::string_view::npos) {
        addWarning("Character data contains ']]>'", startOffset);
      }

      // Create new data node
      XMLNode data = XMLNode::CreateDataNode(document_, dataStrAllocated);
      data.setSourceStartOffset(startOffset);
      data.setSourceEndOffset(endOffset);
      data.setValueLocation(SourceRange{startOffset, endOffset});
      node.appendChild(data);

      // Add data to parent node as well
      node.setValue(dataStrAllocated);
      node.setValueLocation(SourceRange{startOffset, endOffset});
    }

    // Return character that ends data
    return std::nullopt;
  }

  /**
   * parseCData: e.g. `<![CDATA[ ... ]]>`
   */
  ParseResult<XMLNode> parseCData(FileOffset startOffset) {
    auto maybeCData = consumeContentsUntilEndString("]]>");
    if (!maybeCData) {
      return createParseError("CDATA node does not end with ']]>'");
    }

    if (auto maybeError = countTreeNode(startOffset)) {
      return std::move(maybeError.value());
    }

    const ChunkedString& cdataStr = maybeCData.value();

    XMLNode cdata = XMLNode::CreateCDataNode(document_, cdataStr.toSingleRcString());
    cdata.setSourceStartOffset(startOffset);
    const FileOffset endOffset = currentOffset(remaining_);
    cdata.setSourceEndOffset(endOffset);
    if (std::optional<SourceRange> openingRange = MakeTrimmedRange(startOffset, endOffset, 0, 3);
        openingRange.has_value() && openingRange->start.offset.has_value() &&
        openingRange->end.offset.has_value() &&
        *openingRange->end.offset >= *openingRange->start.offset + 9) {
      cdata.setOpeningTagLocation(SourceRange{
          openingRange->start,
          FileOffset::Offset(*openingRange->start.offset + 9),
      });
    }
    if (std::optional<SourceRange> closingRange = MakeTrimmedRange(startOffset, endOffset, 9, 0);
        closingRange.has_value() && closingRange->end.offset.has_value() &&
        *closingRange->end.offset >= 3) {
      cdata.setClosingTagLocation(SourceRange{
          FileOffset::Offset(*closingRange->end.offset - 3),
          closingRange->end,
      });
    }
    if (std::optional<SourceRange> valueRange = MakeTrimmedRange(startOffset, endOffset, 9, 3)) {
      cdata.setValueLocation(*valueRange);
    }
    return cdata;
  }

  /**
   * parseEntityDeclInDoctype: given a snippet like `<!ENTITY name "value">`
   * or `<!ENTITY % name "value">` or with SYSTEM, store it in the entity registry.
   *
   * We do not fully expand parameter entities inside the entity value except for
   * what your test suite already covers. If you need more advanced expansions, you
   * can unify this with a more thorough parser approach.
   */
  std::optional<ParseDiagnostic> parseEntityDeclInDoctype(ChunkedString& decl) {
    // The string starts with `<!ENTITY` ... ends with '>'
    static constexpr std::string_view kPrefix = "<!ENTITY";
    assert(decl.starts_with(kPrefix) && "Expected '<!ENTITY' in parseEntityDeclInDoctype");
    decl.remove_prefix(kPrefix.size());

    // Skip whitespace
    skipWhitespace(decl);

    components::EntityType entityType = components::EntityType::General;
    if (tryConsume(decl, "%")) {
      entityType = components::EntityType::Parameter;
      skipWhitespace(decl);
    }

    // Parse entity name
    ChunkedString entityName = consumeName(decl);
    if (entityName.empty()) {
      return createParseError("Expected entity name");
    }

    skipWhitespace(decl);

    bool isExternal = false;
    ChunkedString entityValue;

    // Check if "SYSTEM" or "PUBLIC"
    if (tryConsume(decl, "SYSTEM") || tryConsume(decl, "PUBLIC")) {
      isExternal = true;
      skipWhitespace(decl);
    }

    const char quote = decl[0];
    if (quote == '"' || quote == '\'') {
      // Parse system identifier
      decl.remove_prefix(1);

      // Read until end quote.
      if (quote == '"') {
        entityValue = consumeMatching<QuotedStringPredicate<'"'>>(decl);
      } else {
        entityValue = consumeMatching<QuotedStringPredicate<'\''>>(decl);
      }

      assert(peek(decl) == quote);
      decl.remove_prefix(1);  // Remove closing quote

      // PUBLIC declarations have a second quoted string (system literal) after the public ID.
      // e.g., <!ENTITY e PUBLIC "pubid" "uri">
      if (isExternal) {
        skipWhitespace(decl);
        if (!decl.empty() && (decl[0] == '"' || decl[0] == '\'')) {
          const char quote2 = decl[0];
          decl.remove_prefix(1);
          if (quote2 == '"') {
            consumeMatching<QuotedStringPredicate<'"'>>(decl);
          } else {
            consumeMatching<QuotedStringPredicate<'\''>>(decl);
          }
          if (!decl.empty() && peek(decl) == quote2) {
            decl.remove_prefix(1);
          }
        }
      }

    } else {
      return createParseError("Expected quoted string in entity decl");
    }

    // Resolve parameter entity references
    auto maybePieces = consumeAndExpandEntities<AnyPredicate, NoParameterEntityPredicate>(
        components::EntityType::Parameter, entityValue);
    if (maybePieces.hasError()) {
      return maybePieces.error();
    }

    if (!tryConsume(decl, ">")) {
      return createParseError("Expected '>' at end of entity declaration");
    }

    const uint64_t declarationBytes = entityName.size() + maybePieces.result().size();
    if (entityDeclarationCount_ >= maxEntityDeclarations_ ||
        declarationBytes > maxEntityDeclarationBytes_ - entityDeclarationBytes_) {
      return createParseError("Maximum entity declaration budget exceeded");
    }

    RcString expandedEntityValue = maybePieces.result().toSingleRcString();

    // Store in the entity declarations
    entityCtx_.addEntityDeclaration(entityType, entityName.toSingleRcString(), expandedEntityValue,
                                    isExternal);
    ++entityDeclarationCount_;
    entityDeclarationBytes_ += declarationBytes;
    return std::nullopt;
  }

  /**
   * Parsing an element of form `<tag ...>` or `<tag .../>`.
   */
  ParseResult<XMLNode> parseElement(FileOffset startOffset) {
    // Enforce the element/significant-node cap and the bounded total allocated node cap.
    if (auto maybeError = countTreeNode(startOffset)) {
      return std::move(maybeError.value());
    }

    // Extract element name
    auto maybeName = consumeQualifiedName();
    if (maybeName.hasError()) {
      return ParseDiagnostic::Error(RcString("Invalid element name: " + maybeName.error().reason),
                                    maybeName.error().range.start);
    }

    // Create element node
    XMLNode element = XMLNode::CreateElementNode(document_, maybeName.result());
    element.setSourceStartOffset(startOffset);

    // Skip whitespace between element name and attributes or >
    skipWhitespace(remaining_);

    // Parse attributes, if any
    if (auto maybeError = parseNodeAttributes(element)) {
      return std::move(maybeError.value());
    }

    // Determine ending type
    if (tryConsume(remaining_, ">")) {
      element.setOpeningTagLocation(SourceRange{startOffset, currentOffset(remaining_)});
      // Enter the element - bump nesting depth before recursing, restore on exit.
      if (nestingDepth_ >= maxNestingDepth_) {
        return createParseError("Maximum element nesting depth exceeded", startOffset);
      }
      ++nestingDepth_;
      auto maybeError = parseNodeContents(element);
      --nestingDepth_;
      if (maybeError) {
        return std::move(maybeError.value());
      }

    } else if (tryConsume(remaining_, "/>")) {
      // Self-closing tag
      element.setOpeningTagLocation(SourceRange{startOffset, currentOffset(remaining_)});
    } else {
      return createParseError("Node not closed with '>' or '/>'");
    }

    element.setSourceEndOffset(currentOffset(remaining_));
    return element;
  }

  /// Increment the element/significant-node counter and total allocated tree-node counter,
  /// returning an error if either configured cap would be exceeded. Called once per parsed
  /// element, non-whitespace data node, retained comment, retained doctype, CDATA, retained
  /// processing instruction, or XML declaration.
  [[nodiscard]] std::optional<ParseDiagnostic> countTreeNode(const FileOffset& where) {
    if (elementCount_ >= maxElements_ || totalAllocatedNodes_ >= maxTotalAllocatedNodes_) {
      return createParseError("Maximum element count exceeded", where);
    }
    ++elementCount_;
    ++totalAllocatedNodes_;
    return std::nullopt;
  }

  /// Increment only the total allocated tree-node counter for whitespace-only Data nodes,
  /// bounding total ECS entity allocations against floods of whitespace split by ignored
  /// comments or processing instructions while keeping pretty-printed indentation outside
  /// `elementCount_`.
  [[nodiscard]] std::optional<ParseDiagnostic> countWhitespaceDataNode(const FileOffset& where) {
    if (totalAllocatedNodes_ >= maxTotalAllocatedNodes_) {
      return createParseError("Maximum element count exceeded", where);
    }
    ++totalAllocatedNodes_;
    return std::nullopt;
  }

  static bool isAsciiXmlTriple(char c0, char c1, char c2) {
    return (c0 == 'x' || c0 == 'X') && (c1 == 'm' || c1 == 'M') && (c2 == 'l' || c2 == 'L');
  }

  /// Returns true if \p name is the 3-character ASCII target `"xml"` in any letter case,
  /// which is reserved by XML 1.0 production [17] (`PITarget`).
  static bool isReservedXmlTarget(const ChunkedString& name) {
    return name.size() == 3 && isAsciiXmlTriple(name[0], name[1], name[2]);
  }

  /// Returns true if \p source starts with `"xml"` (any ASCII case) followed by XML whitespace
  /// or `?>`. Targets that merely begin with `"xml"` (such as `xml-stylesheet` or `xmlfoo`)
  /// are ordinary processing instructions.
  bool startsWithXmlDeclarationTarget(const ChunkedString& source) const {
    if (source.size() < 4 || !isAsciiXmlTriple(source[0], source[1], source[2])) {
      return false;
    }

    const char next = source[3];
    if (isWhitespace(next)) {
      return true;
    }

    return next == '?' && source.size() >= 5 && source[4] == '>';
  }

  void recordDoctypePlacement(const FileOffset& startOffset) {
    if (nestingDepth_ > 0 || sawRootElement_) {
      addWarning("DOCTYPE declaration is only allowed in the prolog", startOffset);
    } else if (sawDoctype_) {
      addWarning("Duplicate DOCTYPE declaration", startOffset);
    }
    sawDoctype_ = true;
  }

  /**
   * Parse a node, dispatch on what comes after `<`
   */
  ParseResult<std::optional<XMLNode>> parseNode(FileOffset startOffset, bool allowXmlDeclaration) {
    // Parse proper node type
    switch (peek(remaining_).value_or('\0')) {
      default:
        // Parse and append element node
        return parseElement(startOffset).template map<std::optional<XMLNode>>([](auto result) {
          return std::make_optional(result);
        });

      case '?':
        remaining_.remove_prefix(1);  // Skip '?'
        if (startsWithXmlDeclarationTarget(remaining_)) {
          if (!allowXmlDeclaration) {
            return createParseError("XML declaration is only allowed at the start of the document",
                                    startOffset);
          }
          remaining_.remove_prefix(3);  // Skip 'xml' (any ASCII case)
          // '<?xml ...?>' - XML declaration
          return parseXMLDeclaration(startOffset)
              .template map<std::optional<XMLNode>>(
                  [](auto result) { return std::make_optional(result); });
        } else {
          // Parse PI
          return parseProcessingInstructions(startOffset);
        }

        UTILS_UNREACHABLE();  // All cases above should return.

      case '!':
        if (tryConsume(remaining_, "!--")) {
          // '<!--' - XML comment
          return parseComment(startOffset);
        } else if (tryConsume(remaining_, "![CDATA[")) {
          // '<![CDATA[' - CDATA
          return parseCData(startOffset).template map<std::optional<XMLNode>>([](auto result) {
            return std::make_optional(result);
          });
        } else if (tryConsume(remaining_, "!DOCTYPE")) {
          // '<!DOCTYPE' - DOCTYPE
          recordDoctypePlacement(startOffset);

          if (!isWhitespace(peek(remaining_).value_or('\0'))) {
            return createParseError("Expected whitespace after '<!DOCTYPE'");
          }

          skipWhitespace(remaining_);
          return parseDoctype(startOffset);
        } else {
          return createParseError("Unrecognized node starting with '<!'");
        }

        UTILS_UNREACHABLE();  // All cases above should return.
    }
  }

  ParseResult<XMLQualifiedNameRef> consumeQualifiedName() {
    const ChunkedString name = consumeName(remaining_);
    if (name.empty()) {
      return createParseError("Expected qualified name, found invalid character");
    }

    if (tryConsume(remaining_, ":")) {
      // Namespace prefix found
      const ChunkedString localName = consumeName(remaining_);
      if (localName.empty()) {
        return createParseError("Expected local part of name after ':', found invalid character");
      }

      return XMLQualifiedNameRef(RcStringOrRef(name.toSingleRcString()),
                                 RcStringOrRef(localName.toSingleRcString()));
    } else {
      return XMLQualifiedNameRef(RcStringOrRef(name.toSingleRcString()));
    }
  }

  /**
   * Parse contents of the node, gather child nodes or text until `</tag>`
   */
  [[nodiscard]] std::optional<ParseDiagnostic> parseNodeContents(XMLNode& node) {
    // For all children and text
    while (true) {
      // Skip whitespace between > and node contents
      const size_t sizeBefore = remaining_.size();
      ChunkedString contentsStart = remaining_;
      skipWhitespace(remaining_);
      const bool hadLeadingWhitespace = (remaining_.size() != sizeBefore);
      std::optional<char> nextChar = peek(remaining_);

      if (!nextChar || nextChar == '\0') {
        return createParseError("Unexpected end of data parsing node contents");
      }

      if (nextChar == '<') {
        // Preserve whitespace-only text between elements. This is significant for SVG text
        // content and xml:space handling, so it must not be discarded when the next token is a
        // child element.
        if (hadLeadingWhitespace) {
          remaining_ = contentsStart;
          if (auto maybeError = parseAndAppendData(node)) {
            return maybeError;
          }
          continue;
        }

        if (tryConsume(remaining_, "</")) {  // Node closing
          const FileOffset closingTagOpenStart = currentOffset(contentsStart);
          const FileOffset closingTagStart = currentOffset(remaining_);

          auto maybeClosingName = consumeQualifiedName();
          if (maybeClosingName.hasError()) {
            return ParseDiagnostic::Error(
                RcString("Invalid closing tag name: " + maybeClosingName.error().reason),
                maybeClosingName.error().range.start);
          }

          if (node.tagName() != maybeClosingName.result()) {
            return createParseError("Mismatched closing tag", closingTagStart);
          }

          skipWhitespace(remaining_);

          if (!tryConsume(remaining_, ">")) {
            return createParseError("Expected '>' for closing tag");
          }

          node.setClosingTagLocation(SourceRange{closingTagOpenStart, currentOffset(remaining_)});
          return std::nullopt;  // Node closed, finished parsing contents
        } else {
          FileOffset startOffset = currentOffset(remaining_);

          // Child node
          remaining_.remove_prefix(1);  // Skip '<'

          auto maybeNode = parseNode(startOffset, /*allowXmlDeclaration=*/false);
          if (maybeNode.hasError()) {
            return maybeNode.error();  // Propagate error
          }

          if (maybeNode.result().has_value()) {
            node.appendChild(maybeNode.result().value());
          }
        }
      } else {
        // Restore to before the whitespace skip so leading whitespace remains part of the text
        // node.
        remaining_ = contentsStart;

        if (auto maybeError = parseAndAppendData(node)) {
          return maybeError;  // Propagate error
        }
      }
    }
  }

  /**
   * Attempt to parse a single attr `name="value"`
   *
   * @returns nullopt if none found.
   */
  ParseResult<std::optional<ParsedAttribute>> parseNextAttribute() {
    const FileOffset attributeStartOffset = currentOffset(remaining_);
    {
      const char nextCh = peek(remaining_).value_or('\0');
      const uint8_t ub = static_cast<uint8_t>(nextCh);
      // Quick check: is the next character a possible NameStartChar?
      // For ASCII, check directly. For multi-byte UTF-8 (>= 0x80), the lead byte starts a
      // multi-byte sequence which could be a valid NameStartChar - let consumeQualifiedName handle
      // full validation.
      if (ub < 0x80 && !IsAsciiNameStartCharNoColon(nextCh)) {
        // No more attributes to parse.
        return std::optional<ParsedAttribute>(std::nullopt);
      }
    }

    auto maybeName = consumeQualifiedName();
    if (maybeName.hasError()) {
      return ParseDiagnostic::Error(RcString("Invalid attribute name: " + maybeName.error().reason),
                                    maybeName.error().range.start);
    }

    const XMLQualifiedNameRef& name = maybeName.result();

    // Skip whitespace after attribute name
    skipWhitespace(remaining_);

    // Skip =
    if (!tryConsume(remaining_, "=")) {
      return createParseError("Attribute name without value, expected '=' followed by a string");
    }

    // Skip whitespace after =
    skipWhitespace(remaining_);

    // Skip quote and remember if it was ' or "
    auto maybeQuote = peek(remaining_);
    if (!maybeQuote || (*maybeQuote != '\'' && *maybeQuote != '"')) {
      return createParseError("Attribute value not enclosed in quotes, expected \" or '");
    }

    const char quote = maybeQuote.value();
    remaining_.remove_prefix(1);
    const FileOffset valueStartOffset = currentOffset(remaining_);

    // Extract attribute value and expand char refs in it
    auto maybeValue = quote == '\'' ? consumeAttributeExpandEntities<'\''>()
                                    : consumeAttributeExpandEntities<'"'>();
    if (maybeValue.hasError()) {
      return std::move(maybeValue.error());
    }
    const FileOffset valueEndOffset = currentOffset(remaining_);

    // Make sure that end quote is present
    if (!tryConsume(remaining_, std::string_view(&quote, 1))) {
      if (quote == '\'') {
        return createParseError("Attribute value not closed with \"'\"");
      } else {
        return createParseError("Attribute value not closed with '\"'");
      }
    }
    const FileOffset attributeEndOffset = currentOffset(remaining_);

    ParsedAttribute result{
        .name = name,
        .value = maybeValue.result().toSingleRcString(),
        .fullRange = SourceRange{attributeStartOffset, attributeEndOffset},
        .valueRange = SourceRange{valueStartOffset, valueEndOffset},
        .quote = quote,
    };
    return std::make_optional(result);
  }

  /**
   * Parse XML attributes of the node, gather all attributes until `>` or `/>`
   */
  [[nodiscard]] std::optional<ParseDiagnostic> parseNodeAttributes(XMLNode& node) {
    uint64_t attributeCount = 0;
    bool requireWhitespaceBeforeNext = false;
    bool hadWhitespaceBeforeCurrent = true;
    // For all attributes
    while (true) {
      const FileOffset beforeAttribute = currentOffset(remaining_);
      ParseResult<std::optional<ParsedAttribute>> maybeAttribute = parseNextAttribute();
      if (maybeAttribute.hasError()) {
        return std::move(maybeAttribute.error());
      }

      const size_t sizeBeforeWhitespace = remaining_.size();
      skipWhitespace(remaining_);
      const bool hadTrailingWhitespace = remaining_.size() != sizeBeforeWhitespace;

      if (maybeAttribute.result().has_value()) {
        if (requireWhitespaceBeforeNext && !hadWhitespaceBeforeCurrent) {
          addWarning("Expected whitespace between attributes", beforeAttribute);
        }
        if (attributeCount >= maxAttributesPerElement_) {
          return createParseError("Maximum attributes-per-element count exceeded", beforeAttribute);
        }
        if (totalAttributeCount_ >= maxTotalAttributes_) {
          return createParseError("Maximum total attribute count exceeded", beforeAttribute);
        }
        ++attributeCount;
        ++totalAttributeCount_;
        const ParsedAttribute& attribute = maybeAttribute.result().value();
        if (warningsActive()) {
          if (node.hasAttribute(attribute.name)) {
            addWarningLazy(
                [&] {
                  return "Duplicate attribute '" + TruncateForWarning(attribute.name.toString()) +
                         "'";
                },
                attribute.fullRange.start);
          }
          if (rawSourceSlice(attribute.valueRange.start, attribute.valueRange.end).find('<') !=
              std::string_view::npos) {
            addWarningLazy(
                [&] {
                  return "Attribute value for '" + TruncateForWarning(attribute.name.toString()) +
                         "' contains '<'";
                },
                attribute.valueRange.start);
          }
          checkNamespaceDeclarationWarning(attribute);
        }
        node.setAttribute(attribute.name, attribute.value);
        node.setAttributeSourceLocation(attribute.name, attribute.fullRange, attribute.valueRange,
                                        attribute.quote);
        requireWhitespaceBeforeNext = true;
        hadWhitespaceBeforeCurrent = hadTrailingWhitespace;
      } else {
        break;
      }
    }

    // Skip whitespace after attributes.
    skipWhitespace(remaining_);

    return std::nullopt;
  }

  static bool HasPseudoAttributeName(const std::vector<XMLParser::XMLPseudoAttribute>& attrs,
                                     const RcString& name) {
    for (const XMLParser::XMLPseudoAttribute& existing : attrs) {
      if (existing.name == name) {
        return true;
      }
    }
    return false;
  }

  static bool IsPredefinedOrNumericEntity(std::string_view entity) {
    if (entity.starts_with('#')) {
      return entity.size() >= 2;
    }
    return entity == "amp" || entity == "lt" || entity == "gt" || entity == "quot" ||
           entity == "apos";
  }

  /// W3C `xml-stylesheet` PseudoAttValue forbids literal `<` and unknown/custom entity references.
  static bool HasValidPseudoAttrRawValue(std::string_view rawValue) {
    if (rawValue.find('<') != std::string_view::npos) {
      return false;
    }
    for (std::size_t pos = rawValue.find('&'); pos != std::string_view::npos;
         pos = rawValue.find('&', pos + 1)) {
      const std::size_t semi = rawValue.find(';', pos + 1);
      if (semi == std::string_view::npos ||
          !IsPredefinedOrNumericEntity(rawValue.substr(pos + 1, semi - pos - 1))) {
        return false;
      }
      pos = semi;
    }
    return true;
  }

public:
  std::optional<std::vector<XMLParser::XMLPseudoAttribute>> parsePseudoAttributes(
      std::size_t maxAttributes) {
    std::vector<XMLParser::XMLPseudoAttribute> result;
    skipWhitespace(remaining_);
    while (!remaining_.empty()) {
      if (result.size() >= maxAttributes) {
        return std::nullopt;
      }
      ParseResult<std::optional<ParsedAttribute>> maybeAttr = parseNextAttribute();
      if (maybeAttr.hasError() || !maybeAttr.result().has_value()) {
        return std::nullopt;
      }
      const ParsedAttribute& attr = maybeAttr.result().value();
      const std::size_t valStart = attr.valueRange.start.offset.value_or(0);
      const std::size_t valEnd = attr.valueRange.end.offset.value_or(valStart);
      if (!attr.name.namespacePrefix.empty() ||
          !HasValidPseudoAttrRawValue(str_.substr(valStart, valEnd - valStart))) {
        return std::nullopt;
      }
      const RcString attrName(attr.name.name);
      if (HasPseudoAttributeName(result, attrName)) {
        return std::nullopt;
      }
      result.push_back(XMLParser::XMLPseudoAttribute{.name = attrName, .value = attr.value});

      const std::size_t remainingBeforeWs = remaining_.size();
      skipWhitespace(remaining_);
      if (!remaining_.empty() && remaining_.size() == remainingBeforeWs) {
        // W3C xml-stylesheet requires whitespace between adjacent pseudo-attributes.
        return std::nullopt;
      }
    }
    return result;
  }
};

/// Removes \p prefix from the start of \p text, if it is there.
bool ConsumeText(std::string_view& text, std::string_view prefix) {
  if (!text.starts_with(prefix)) {
    return false;
  }
  text.remove_prefix(prefix.size());
  return true;
}

/// Removes \p name from the start of \p text, if it is there.
bool ConsumeName(std::string_view& text, const XMLQualifiedNameRef& name) {
  return (name.namespacePrefix.empty() ||
          (ConsumeText(text, name.namespacePrefix) && ConsumeText(text, ":"))) &&
         ConsumeText(text, name.name);
}

void SkipWhitespace(std::string_view& text) {
  text.remove_prefix(std::min(text.find_first_not_of(" \t\r\n"), text.size()));
}

}  // namespace

ParseResult<XMLDocument> XMLParser::Parse(std::string_view str, const Options& options) {
  ParseWarningSink disabledSink = ParseWarningSink::Disabled();
  return Parse(str, disabledSink, options);
}

ParseResult<XMLDocument> XMLParser::Parse(std::string_view str, ParseWarningSink& warningSink,
                                          const Options& options) {
  gPublicParseInvocations.fetch_add(1, std::memory_order_relaxed);
  if (str.size() > options.maximumInputSize) {
    return ParseDiagnostic::Error("XML source exceeds maximum input size", FileOffset::Offset(0));
  }

  const DetectedInputEncoding detectedEncoding = DetectInputEncoding(str);
  std::string transcodedUtf8;
  std::string_view utf8Source = str;
  if (detectedEncoding != DetectedInputEncoding::Utf8) {
    auto maybeTranscoded = TranscodeUtf16ToUtf8(str, detectedEncoding, options.maximumInputSize);
    if (maybeTranscoded.hasError()) {
      return std::move(maybeTranscoded.error());
    }
    transcodedUtf8 = std::move(maybeTranscoded.result());
    utf8Source = transcodedUtf8;
  } else if (auto diagnostic = ValidateXmlSource(utf8Source)) {
    return std::move(*diagnostic);
  }

  XMLParserImpl parser(utf8Source, options, detectedEncoding, &warningSink);
  return parser.parse();
}

std::optional<std::vector<XMLParser::XMLPseudoAttribute>> XMLParser::ParsePseudoAttributes(
    std::string_view data, std::size_t maxAttributes) {
  Options options;
  options.parseCustomEntities = false;
  if (data.size() > options.maximumInputSize || ValidateXmlSource(data).has_value()) {
    return std::nullopt;
  }
  XMLParserImpl parser(data, options, DetectedInputEncoding::Utf8);
  return parser.parsePseudoAttributes(maxAttributes);
}

namespace internal {
std::uint64_t PublicParseInvocationCountForTesting() {
  return gPublicParseInvocations.load(std::memory_order_relaxed);
}
}  // namespace internal

std::optional<XMLParser::Options> XMLParser::SourceOptions(const XMLDocument& document) {
  const auto& context = document.sharedRegistry()->ctx().get<components::XMLDocumentContext>();
  const auto& captured = context.sourceParserOptions;
  const XMLSourceStore* store = document.sourceStore();
  if (!store || !captured || captured->sourceStore.lock().get() != store) {
    return std::nullopt;
  }
  Options options = captured->options;
  options.maximumInputSize =
      std::min(options.maximumInputSize, store->resourceLimits().maximumSourceSize);
  options.maxElements = std::min(options.maxElements, context.maximumSourceEditTreeNodes);
  options.maxNestingDepth = std::min(options.maxNestingDepth, context.maximumSourceEditTreeDepth);
  options.maxTotalAttributes =
      std::min(options.maxTotalAttributes, context.maximumSourceEditTotalAttributes);
  return options;
}

std::optional<SourceRange> XMLParser::GetAttributeLocation(
    std::string_view str, FileOffset elementStartOffset, const XMLQualifiedNameRef& attributeName) {
  if (!elementStartOffset.offset) {
    return std::nullopt;
  }

  // Bounds-check the offset against the source length. Callers may pass an offset
  // from a prior parse that no longer lines up with the current source (e.g. the
  // editor's source buffer has been edited since). `string_view::substr` throws
  // `std::out_of_range` on `pos > size()`, which under `-fno-exceptions` terminates.
  // Degrade gracefully instead.
  const std::size_t offset = elementStartOffset.offset.value();
  if (offset > str.size()) {
    return std::nullopt;
  }

  Options reparseOptions;
  // To avoid unnecessary conversion when we're going to discard the values anyway.
  reparseOptions.disableEntityTranslation = true;

  const std::string_view elementToEnd = str.substr(offset);
  XMLParserImpl parser(elementToEnd, reparseOptions);
  if (auto attributeLocationInElement = parser.getElementAttributeLocation(attributeName)) {
    SourceRange result{attributeLocationInElement->start.addParentOffset(elementStartOffset),
                       attributeLocationInElement->end.addParentOffset(elementStartOffset)};
    return result;
  }

  return std::nullopt;
}

std::optional<std::size_t> XMLParser::FindOpeningTagEnd(std::string_view source,
                                                        std::size_t tagStart) {
  if (tagStart >= source.size() || source[tagStart] != '<') {
    return std::nullopt;
  }

  constexpr std::string_view kDelimiters = "<>\"'";
  std::size_t pos = source.find_first_of(kDelimiters, tagStart + 1);
  while (pos != std::string_view::npos && (source[pos] == '"' || source[pos] == '\'')) {
    const std::size_t closingQuote = source.find(source[pos], pos + 1);
    if (closingQuote == std::string_view::npos) {
      return std::nullopt;
    }
    pos = source.find_first_of(kDelimiters, closingQuote + 1);
  }

  if (pos == std::string_view::npos || source[pos] != '>') {
    return std::nullopt;
  }
  return pos + 1;
}

std::optional<XMLOpeningTagLocation> XMLParser::GetOpeningTagLocation(
    std::string_view source, std::size_t tagStart, const XMLQualifiedNameRef& tagName,
    XMLNode::Type type) {
  const std::optional<std::size_t> end = FindOpeningTagEnd(source, tagStart);
  if (!end.has_value()) {
    return std::nullopt;
  }

  const std::string_view tag = source.substr(tagStart, *end - tagStart);
  std::string_view afterName = tag;
  const bool hasName = type == XMLNode::Type::XMLDeclaration
                           ? ConsumeText(afterName, "<?xml")
                           : ConsumeText(afterName, "<") && ConsumeName(afterName, tagName);
  if (!hasName || afterName.find_first_of(" \t\r\n/>?") != 0) {
    return std::nullopt;
  }

  const bool selfClosing = tag.ends_with("/>");
  return XMLOpeningTagLocation{
      .start = tagStart,
      .closeStart = *end - (selfClosing || tag.ends_with("?>") ? 2 : 1),
      .end = *end,
      .selfClosing = selfClosing,
  };
}

std::optional<XMLAttributeSourceLocation> XMLParser::GetAttributeValueLocation(
    std::string_view source, const SourceRange& attributeRange,
    const XMLQualifiedNameRef& attributeName) {
  const std::optional<std::size_t> start = attributeRange.start.offset;
  const std::optional<std::size_t> end = attributeRange.end.offset;
  if (!start.has_value() || !end.has_value() || *end < *start || *end > source.size()) {
    return std::nullopt;
  }

  std::string_view text = source.substr(*start, *end - *start);
  if (!ConsumeName(text, attributeName)) {
    return std::nullopt;
  }
  SkipWhitespace(text);
  if (!ConsumeText(text, "=")) {
    return std::nullopt;
  }
  SkipWhitespace(text);

  const bool isQuoted = text.starts_with('"') || text.starts_with('\'');
  if (!isQuoted || text.find(text.front(), 1) != text.size() - 1) {
    return std::nullopt;
  }
  return XMLAttributeSourceLocation{
      .fullRange = attributeRange,
      .valueRange =
          SourceRange{FileOffset::Offset(*end - text.size() + 1), FileOffset::Offset(*end - 1)},
      .quote = text.front(),
  };
}

bool XMLParser::IsCompleteOpeningTag(std::string_view str, const XMLQualifiedNameRef& tagName) {
  Options options;
  options.disableEntityTranslation = true;
  XMLParserImpl parser(str, options);
  return parser.isCompleteOpeningTag(tagName);
}

}  // namespace donner::xml
