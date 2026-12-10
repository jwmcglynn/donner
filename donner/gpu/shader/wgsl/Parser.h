#pragma once
/// @file
/// C++20 constexpr parser and validator for Donner's bounded WGSL frontend profile.

#include <bit>
#include <cstdint>
#include <limits>
#include <optional>
#include <string_view>

#include "donner/gpu/GpuLimits.h"
#include "donner/gpu/shader/wgsl/Module.h"
#include "donner/gpu/shader/wgsl/Number.h"
#include "donner/gpu/shader/wgsl/Uniformity.h"

namespace donner::gpu::shader::wgsl {

/// Reason parsing or validation rejected a WGSL module.
enum class ErrorCode : uint8_t {
  None,
  SourceTooLarge,
  NonAsciiSource,
  TokenLimit,
  IdentifierLimit,
  StructLimit,
  StructMemberLimit,
  BindingLimit,
  SymbolLimit,
  ExpressionLimit,
  StatementLimit,
  FunctionLimit,
  NestingLimit,
  UnexpectedToken,
  UnsupportedConstruct,
  InvalidLiteral,
  InvalidIdentifier,
  InvalidConstantExpression,
  DuplicateName,
  DuplicateBinding,
  UnknownName,
  UnknownType,
  TypeMismatch,
  InvalidAttribute,
  InvalidBinding,
  InvalidLayout,
  ImmutableAssignment,
  InvalidCall,
  InvalidReturn,
  InvalidCondition,
  InvalidLoop,
  MissingReturn,
  UnreachableStatement,
  InvalidSwitch,
  NonUniformControl,
  UniformityLimit,
  InvalidStage,
  InvalidPointer,
};

/// A fail-closed parser diagnostic.
struct Diagnostic {
  ErrorCode code = ErrorCode::None;  //!< Rejection category.
  SourceSpan span;                   //!< Source bytes that caused the rejection.
};

/// Result of parsing a bounded WGSL source string.
struct ParseResult {
  Module module;          //!< Valid only when hasResult() is true.
  Diagnostic diagnostic;  //!< None for a successful result.

  /// Returns true if parsing and validation completed successfully.
  constexpr bool hasResult() const {
    return diagnostic.code == ErrorCode::None && module.isValid();
  }
};

namespace detail {

/// Lexical token categories recognized by the WGSL parser.
enum class TokenKind : uint8_t {
  BitAnd,
  End,
  Identifier,
  Number,
  At,
  LeftParen,
  RightParen,
  LeftBrace,
  RightBrace,
  LeftBracket,
  RightBracket,
  LeftAngle,
  RightAngle,
  Comma,
  Colon,
  Semicolon,
  Dot,
  Plus,
  Minus,
  Star,
  Slash,
  Percent,
  Assign,
  Equal,
  NotEqual,
  Less,
  LessEqual,
  Greater,
  GreaterEqual,
  Not,
  And,
  Or,
  Arrow,
  PlusAssign,
  MinusAssign,
  ShiftLeft,
  ShiftRight,
  ShiftLeftAssign,
  ShiftRightAssign,
};

/// Lexical token retaining its source spelling and location.
struct Token {
  TokenKind kind = TokenKind::End;  //!< Lexical token category.
  SourceSpan span;                  //!< Source byte range occupied by the token.
  std::string_view text;            //!< Borrowed spelling within the shader source.
};

/// Mapping from one punctuation character to its token category.
struct PunctuationEntry {
  char character;  //!< Punctuation character recognized by this entry.
  TokenKind kind;  //!< Lexical token category.
};

/// Single-character punctuation spellings and their token kinds.
inline constexpr PunctuationEntry kSingleCharacterPunctuation[] = {
    {'@', TokenKind::At},           {'(', TokenKind::LeftParen},  {')', TokenKind::RightParen},
    {'{', TokenKind::LeftBrace},    {'}', TokenKind::RightBrace}, {'[', TokenKind::LeftBracket},
    {']', TokenKind::RightBracket}, {',', TokenKind::Comma},      {':', TokenKind::Colon},
    {';', TokenKind::Semicolon},    {'.', TokenKind::Dot},        {'*', TokenKind::Star},
    {'/', TokenKind::Slash},        {'%', TokenKind::Percent},
};

/// Names disallowed for declarations by the supported WGSL grammar.
inline constexpr std::string_view kReservedDeclarationNames[] = {
    "alias",
    "array",
    "atomic",
    "attribute",
    "binding_array",
    "bitcast",
    "bool",
    "break",
    "case",
    "clamp",
    "compute",
    "const",
    "const_assert",
    "continue",
    "continuing",
    "default",
    "diagnostic",
    "discard",
    "do",
    "else",
    "enable",
    "enum",
    "exp",
    "f16",
    "f32",
    "false",
    "fn",
    "for",
    "fragment",
    "function",
    "handle",
    "i32",
    "if",
    "let",
    "loop",
    "mat2x2",
    "mat3x3",
    "mat4x4",
    "override",
    "private",
    "ptr",
    "read",
    "read_write",
    "ref",
    "requires",
    "return",
    "sampler",
    "storage",
    "struct",
    "switch",
    "texture_2d",
    "texture_storage_2d",
    "textureDimensions",
    "textureLoad",
    "textureSample",
    "textureStore",
    "true",
    "typedef",
    "u32",
    "uniform",
    "using",
    "var",
    "vec2",
    "vec3",
    "vec4",
    "vertex",
    "while",
    "workgroup",
    "write",
    "any",
    "ceil",
    "min",
    "select",
};

// The parser runs inside the C++ constant evaluator. Clang charges every executed statement and
// function call against the step budget of the constant being initialized. The tables below let
// per-byte and per-name work be one array lookup instead of a helper call or a scan of every entry.
// They are built once per translation unit in their own constant evaluation and indexed as built-in
// arrays, which cost no evaluator steps.

/// Lexical classes of each byte, plus the token kind of each single-character punctuator.
struct LexicalTable {
  static constexpr uint8_t kSpace = 1;            //!< Whitespace between tokens.
  static constexpr uint8_t kIdentifierStart = 2;  //!< ASCII letter or `_`.
  static constexpr uint8_t kDigit = 4;            //!< ASCII decimal digit.
  /// A byte that continues an identifier.
  static constexpr uint8_t kIdentifierContinue = kIdentifierStart | kDigit;

  uint8_t classes[256] = {};        //!< Class bits for each byte value.
  TokenKind punctuation[256] = {};  //!< Single-character punctuator kind, or End.
};

/// Returns whether byte \p ch separates tokens.
constexpr bool IsSpaceByte(int ch) {
  return ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r';
}

/// Returns whether byte \p ch can start an identifier.
constexpr bool IsIdentifierStartByte(int ch) {
  return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || ch == '_';
}

/// Returns the \ref LexicalTable class bits of byte \p ch.
constexpr uint8_t ByteClasses(int ch) {
  const bool digit = ch >= '0' && ch <= '9';
  return static_cast<uint8_t>((IsSpaceByte(ch) ? LexicalTable::kSpace : 0) |
                              (IsIdentifierStartByte(ch) ? LexicalTable::kIdentifierStart : 0) |
                              (digit ? LexicalTable::kDigit : 0));
}

/// Builds \ref LexicalTable from the character classes and \ref kSingleCharacterPunctuation.
constexpr LexicalTable MakeLexicalTable() {
  LexicalTable table;
  for (int ch = 0; ch < 256; ++ch) {
    table.classes[ch] = ByteClasses(ch);
    table.punctuation[ch] = TokenKind::End;
  }
  for (const PunctuationEntry& entry : kSingleCharacterPunctuation) {
    table.punctuation[static_cast<unsigned char>(entry.character)] = entry.kind;
  }
  return table;
}

/// Byte classes and punctuators for the lexer.
inline constexpr LexicalTable kLexicalTable = MakeLexicalTable();

/// Indices of a name table grouped by first byte, so a lookup compares only the names that share
/// the candidate's first byte.
template <size_t N>
struct NameBuckets {
  static_assert(N < 256, "Name bucket indices are stored in 8 bits");
  uint8_t order[N] = {};    //!< Table indices, grouped by first byte in table order.
  uint8_t begin[257] = {};  //!< Names starting with byte `c` are `order[begin[c]..begin[c+1])`.
};

/// Groups the names of \p entries by first byte, keeping table order within each group.
/// @param entries Name table.
/// @param name Returns the name of one entry; names are non-empty.
template <typename Entry, size_t N, typename NameOf>
constexpr NameBuckets<N> BucketNames(const Entry (&entries)[N], NameOf name) {
  NameBuckets<N> buckets;
  for (size_t i = 0; i < N; ++i) {
    ++buckets.begin[static_cast<unsigned char>(name(entries[i])[0]) + 1];
  }
  uint8_t cursor[256] = {};
  for (int ch = 0; ch < 256; ++ch) {
    buckets.begin[ch + 1] += buckets.begin[ch];
    cursor[ch] = buckets.begin[ch];
  }
  for (size_t i = 0; i < N; ++i) {
    buckets.order[cursor[static_cast<unsigned char>(name(entries[i])[0])]++] =
        static_cast<uint8_t>(i);
  }
  return buckets;
}

/// Returns whether every name in \p entries is non-empty, as \ref BucketNames requires.
template <typename Entry, size_t N, typename NameOf>
constexpr bool NamesNonEmpty(const Entry (&entries)[N], NameOf name) {
  for (const Entry& entry : entries) {
    if (name(entry).empty()) {
      return false;
    }
  }
  return true;
}

/// Returns a string table entry itself as its name.
inline constexpr auto kSelfName = [](std::string_view entry) { return entry; };

/// \ref kReservedDeclarationNames grouped by first byte.
static_assert(NamesNonEmpty(kReservedDeclarationNames, kSelfName));
inline constexpr auto kReservedDeclarationBuckets =
    BucketNames(kReservedDeclarationNames, kSelfName);

/// Private parser state. All storage is fixed-size and constexpr-compatible.
class Parser {
public:
  /// Borrows input for the parser lifetime; parsed modules retain their own text.
  /// @param source WGSL input text.
  constexpr explicit Parser(std::string_view source)
      : source_(source), sourceData_(source.data()), sourceSize_(source.size()) {
    scopeStarts_[0] = 0;
    scopeDepth_ = 1;
    InitializeSourceCopy();
    Next();
  }

  /// Parses a full source module.
  constexpr ParseResult parse() {
    while (!failed() && token_.kind != TokenKind::End) {
      if (Match(TokenKind::Semicolon)) {
        continue;
      }
      Attributes attributes;
      ParseLeadingAttributes(&attributes);
      if (MatchIdentifier("struct")) {
        if (attributes.any()) {
          Fail(ErrorCode::InvalidAttribute, token_.span);
        } else {
          ParseStruct();
        }
      } else if (MatchIdentifier("const")) {
        if (attributes.any()) {
          Fail(ErrorCode::InvalidAttribute, token_.span);
        }
        ParseConstant();
      } else if (MatchIdentifier("var")) {
        ParseBinding(attributes);
      } else if (MatchIdentifier("fn")) {
        ParseFunction(attributes);
      } else {
        Fail(ErrorCode::UnexpectedToken, token_.span);
      }
    }
    if (!failed()) {
      ValidateTemplateStarts();
      ValidateBufferRootTypes();
      ValidateUniformity();
      module_.valid = !failed();
    }
    return ParseResult{module_, diagnostic_};
  }

private:
  struct Attributes {
    bool hasGroup = false;
    bool hasBinding = false;
    bool compute = false;
    bool vertex = false;
    bool fragment = false;
    bool hasWorkgroupSize = false;
    BuiltinValue builtin = BuiltinValue::None;
    uint32_t location = UINT32_MAX;
    bool flat = false;
    uint32_t group = 0;
    uint32_t binding = 0;
    uint32_t workgroupX = 1;
    uint32_t workgroupY = 1;
    uint32_t workgroupZ = 1;

    constexpr bool any() const {
      return hasGroup || hasBinding || compute || vertex || fragment || hasWorkgroupSize ||
             interface().present();
    }

    constexpr bool nonInterface() const {
      return hasGroup || hasBinding || compute || vertex || fragment || hasWorkgroupSize;
    }

    constexpr InterfaceDecoration interface() const { return {builtin, location, flat}; }
  };

  struct ExpressionInfo {
    ArenaId id = kInvalidArenaId;
    bool mutableLvalue = false;
    ArenaId rootSymbol = kInvalidArenaId;
    int32_t i32UpperBound = std::numeric_limits<int32_t>::max();
    uint8_t ungroupedBinary = 0;
    /// Complete source of a parenthesized or unary expression, whose node span leaves out a
    /// closing parenthesis; empty when the node span is complete. See \ref SyntaxOf.
    SourceSpan syntax;
  };

  struct BlockInfo {
    ArenaId first = kInvalidArenaId;
    ArenaId last = kInvalidArenaId;
    bool alwaysTerminates = false;
  };

  static constexpr uint32_t kUnknownBound = std::numeric_limits<uint32_t>::max();

  constexpr void ValidateBufferRootTypes() {
    for (uint16_t b = 0; b < module_.bindingCount; ++b) {
      const Binding& binding = module_.bindings[b];
      if (binding.type.kind != TypeKind::Struct) {
        continue;
      }
      for (uint16_t other = 0; other < module_.bindingCount; ++other) {
        if (module_.bindings[other].type.kind == TypeKind::Array &&
            module_.bindings[other].type.elementType() == binding.type) {
          Fail(ErrorCode::UnsupportedConstruct, binding.nameSpan);
        }
      }
      for (uint16_t i = 0; i < module_.structMemberCount; ++i) {
        if (module_.structMembers[i].type == binding.type) {
          Fail(ErrorCode::UnsupportedConstruct, binding.nameSpan);
        }
      }
    }
  }

  constexpr void ValidateUniformity() {
    const auto uniformity = AnalyzeUniformity(module_);
    switch (uniformity.error) {
      case UniformityError::None: break;
      case UniformityError::NonUniformControl:
        Fail(ErrorCode::NonUniformControl, uniformity.span);
        break;
      case UniformityError::InvalidStage: Fail(ErrorCode::InvalidStage, uniformity.span); break;
      case UniformityError::AfterDiscard:
        Fail(ErrorCode::UnsupportedConstruct, uniformity.span);
        break;
      default: Fail(ErrorCode::UniformityLimit, uniformity.span); break;
    }
  }

  constexpr void InitializeSourceCopy() {
    if (sourceSize_ > ModuleLimits::kMaxSourceBytes) {
      Fail(ErrorCode::SourceTooLarge, SourceSpan{0, static_cast<uint32_t>(sourceSize_)});
      return;
    }
    module_.sourceByteCount = static_cast<uint32_t>(sourceSize_);
    char* destination = module_.sourceBytes.data();
    // This loop runs over every source byte in the constant evaluator, so it keeps the check in
    // its header and one statement in its body.
    uint32_t i = 0;
    for (; i < module_.sourceByteCount && static_cast<unsigned char>(sourceData_[i]) <= 0x7f; ++i) {
      destination[i] = sourceData_[i];
    }
    if (i < module_.sourceByteCount) {
      Fail(ErrorCode::NonAsciiSource, SourceSpan{i, i + 1});
    }
  }

  constexpr bool failed() const { return diagnostic_.code != ErrorCode::None; }

  constexpr bool HasExpression(ArenaId id) const { return id < module_.expressionCount; }

  constexpr Expression& ExpressionAt(ArenaId id) {
    return HasExpression(id) ? module_.expressions[id] : invalidExpression_;
  }

  constexpr const Expression& ExpressionAt(ArenaId id) const {
    return HasExpression(id) ? module_.expressions[id] : invalidExpression_;
  }

  constexpr bool HasStatement(ArenaId id) const { return id < module_.statementCount; }

  constexpr const Statement& StatementAt(ArenaId id) const {
    return HasStatement(id) ? module_.statements[id] : invalidStatement_;
  }

  constexpr bool HasSymbol(ArenaId id) const { return id < module_.symbolCount; }

  constexpr const Symbol& SymbolAt(ArenaId id) const {
    return HasSymbol(id) ? module_.symbols[id] : invalidSymbol_;
  }

  constexpr void Fail(ErrorCode code, SourceSpan span) {
    if (!failed()) {
      diagnostic_ = Diagnostic{code, span};
    }
  }

  /// Returns whether \p ch has any of the \ref LexicalTable class bits in \p classes.
  static constexpr bool HasClass(char ch, uint8_t classes) {
    return (kLexicalTable.classes[static_cast<unsigned char>(ch)] & classes) != 0;
  }

  /// Skips whitespace and line comments. Its loops test bytes inline in their headers: an
  /// empty-bodied loop costs the constant evaluator one step per byte, where a helper call or a
  /// multi-statement body costs several.
  constexpr void SkipTrivia() {
    while (true) {
      for (; cursor_ < sourceSize_ &&
             (kLexicalTable.classes[static_cast<unsigned char>(sourceData_[cursor_])] &
              LexicalTable::kSpace);
           ++cursor_) {}
      if (cursor_ + 1 < sourceSize_ && sourceData_[cursor_] == '/' &&
          sourceData_[cursor_ + 1] == '/') {
        cursor_ += 2;
        for (; cursor_ < sourceSize_ && sourceData_[cursor_] != '\n'; ++cursor_) {}
        continue;
      }
      return;
    }
  }

  /// Lexes the next token and applies WGSL's template-list discovery to it.
  constexpr void Next() {
    LexToken();
    if (!failed()) {
      DiscoverTemplateToken(token_);
    }
  }

  constexpr void LexToken() {
    if (failed()) {
      token_ = Token{};
      return;
    }
    SkipTrivia();
    if (tokenCount_++ >= ModuleLimits::kMaxTokens) {
      Fail(ErrorCode::TokenLimit,
           SourceSpan{static_cast<uint32_t>(cursor_), static_cast<uint32_t>(cursor_)});
      return;
    }
    const uint32_t begin = static_cast<uint32_t>(cursor_);
    if (cursor_ == sourceSize_) {
      token_ = Token{TokenKind::End, SourceSpan{begin, begin}, {}};
      return;
    }
    const char ch = sourceData_[cursor_++];
    if (HasClass(ch, LexicalTable::kIdentifierStart)) {
      return ScanIdentifier(begin);
    }
    if (StartsNumber(ch)) {
      return ScanNumber(begin);
    }
    const TokenKind kind = Punctuation(ch);
    if (kind == TokenKind::End) {
      Fail(ErrorCode::UnexpectedToken, SourceSpan{begin, static_cast<uint32_t>(cursor_)});
      return;
    }
    token_ = MakeToken(kind, begin);
  }

  /// Returns whether p ch, already consumed, starts a numeric literal: a digit, or a `.` that a
  /// digit follows.
  constexpr bool StartsNumber(char ch) const {
    return (ch >= '0' && ch <= '9') || (ch == '.' && cursor_ < sourceSize_ &&
                                        sourceData_[cursor_] >= '0' && sourceData_[cursor_] <= '9');
  }

  constexpr void ScanIdentifier(uint32_t begin) {
    for (; cursor_ < sourceSize_ &&
           (kLexicalTable.classes[static_cast<unsigned char>(sourceData_[cursor_])] &
            LexicalTable::kIdentifierContinue);
         ++cursor_) {}
    token_ = MakeToken(TokenKind::Identifier, begin);
  }

  constexpr void ScanNumber(uint32_t begin) {
    const bool hex = begin + 1 < sourceSize_ && sourceData_[begin] == '0' &&
                     (sourceData_[begin + 1] == 'x' || sourceData_[begin + 1] == 'X');
    while (cursor_ < sourceSize_) {
      const char ch = sourceData_[cursor_];
      if (HasClass(ch, LexicalTable::kIdentifierContinue) || ch == '.') {
        ++cursor_;
        continue;
      }
      const char previous = sourceData_[cursor_ - 1];
      if ((ch == '+' || ch == '-') &&
          (hex ? previous == 'p' || previous == 'P' : previous == 'e' || previous == 'E')) {
        ++cursor_;
        continue;
      }
      break;
    }
    token_ = MakeToken(TokenKind::Number, begin);
  }

  constexpr TokenKind Punctuation(char ch) {
    if (TokenKind kind = SingleCharacterPunctuation(ch); kind != TokenKind::End) {
      return kind;
    }
    return TwoCharacterPunctuation(ch);
  }

  constexpr TokenKind SingleCharacterPunctuation(char ch) const {
    return kLexicalTable.punctuation[static_cast<unsigned char>(ch)];
  }

  constexpr TokenKind TwoCharacterPunctuation(char ch) {
    switch (ch) {
      case '<':
        return AnglePunctuation('<', TokenKind::Less, TokenKind::LessEqual, TokenKind::ShiftLeft,
                                TokenKind::ShiftLeftAssign);
      case '>':
        return AnglePunctuation('>', TokenKind::Greater, TokenKind::GreaterEqual,
                                TokenKind::ShiftRight, TokenKind::ShiftRightAssign);
      case '+': return PunctuationSuffix('=', TokenKind::PlusAssign, TokenKind::Plus);
      case '-':
        if (Peek('>')) {
          return TokenKind::Arrow;
        }
        return PunctuationSuffix('=', TokenKind::MinusAssign, TokenKind::Minus);
      case '=': return PunctuationSuffix('=', TokenKind::Equal, TokenKind::Assign);
      case '!': return PunctuationSuffix('=', TokenKind::NotEqual, TokenKind::Not);
      case '&': return PunctuationSuffix('&', TokenKind::And, TokenKind::BitAnd);
      case '|': return PunctuationSuffix('|', TokenKind::Or, TokenKind::End);
      default: return TokenKind::End;
    }
  }

  constexpr TokenKind PunctuationSuffix(char expected, TokenKind paired, TokenKind single) {
    return Peek(expected) ? paired : single;
  }

  /// Lexes a comparison, a shift or a shift assignment that begins with p angle. A doubled `>`
  /// stays one shift token here; \ref ExpectTemplateEnd splits it where it closes nested
  /// template lists.
  /// @param angle The angle bracket already consumed. @param single The bare comparison.
  /// @param orEqual The comparison with `=`. @param shift The doubled angle.
  /// @param shiftAssign The doubled angle with `=`.
  constexpr TokenKind AnglePunctuation(char angle, TokenKind single, TokenKind orEqual,
                                       TokenKind shift, TokenKind shiftAssign) {
    if (Peek(angle)) {
      return PunctuationSuffix('=', shiftAssign, shift);
    }
    return PunctuationSuffix('=', orEqual, single);
  }

  constexpr bool Peek(char expected) {
    if (cursor_ < sourceSize_ && sourceData_[cursor_] == expected) {
      ++cursor_;
      return true;
    }
    return false;
  }

  constexpr Token MakeToken(TokenKind kind, uint32_t begin) const {
    const uint32_t end = static_cast<uint32_t>(cursor_);
    return Token{kind, SourceSpan{begin, end}, source_.substr(begin, end - begin)};
  }

  constexpr bool Match(TokenKind kind) {
    if (token_.kind != kind) {
      return false;
    }
    Next();
    return true;
  }

  template <size_t N>
  constexpr bool MatchIdentifier(const char (&text)[N]) const {
    return token_.kind == TokenKind::Identifier && TextEquals(token_.text, text);
  }

  constexpr Token Expect(TokenKind kind) {
    Token result = token_;
    if (!Match(kind)) {
      Fail(ErrorCode::UnexpectedToken, token_.span);
    }
    return result;
  }

  /// How the parser read the `<` of a template-list candidate.
  enum class AngleUse : uint8_t {
    Unread,         //!< Not consumed yet.
    Comparison,     //!< Consumed as the `<` operator.
    TemplateStart,  //!< Consumed as the start of a type's template list.
  };

  /// One unclosed `<` that may start a template list.
  struct TemplateCandidate {
    uint16_t position = 0;            //!< Source offset of the `<`.
    uint16_t depth = 0;               //!< Parenthesis and bracket nesting depth at the `<`.
    AngleUse use = AngleUse::Unread;  //!< How the parser read the `<`.
  };

  /// Maximum pending candidates. A `<` after an identifier stays pending until a `>`, a closing
  /// bracket, `&&`, `||` or a delimiter ends it; a module that holds more at once, such as a type
  /// nested in 257 template lists, fails with NestingLimit.
  static constexpr uint16_t kMaxTemplateCandidates = 256;

  /// State of WGSL's template-list discovery between tokens.
  struct TemplateDiscovery {
    std::array<TemplateCandidate, kMaxTemplateCandidates> pending = {};  //!< Unclosed candidates.
    uint16_t count = 0;                       //!< Number of entries in pending.
    uint16_t depth = 0;                       //!< Current nesting depth.
    TokenKind previous = TokenKind::End;      //!< Kind of the preceding token.
    std::array<uint16_t, 2> closedEnds = {};  //!< `>` offsets where the latest token closed a list.
    uint8_t closedCount = 0;                  //!< Number of entries in closedEnds.
    bool droppedStart = false;                //!< A type's template start was dropped unclosed.
    uint16_t droppedStartPosition = 0;        //!< Offset of the first such start.
  };

  // Template-list offsets are stored in 16 bits.
  static_assert(ModuleLimits::kMaxSourceBytes <= 65536);

  /**
   * Applies WGSL's template-list discovery to the token just lexed.
   *
   * WGSL discovers template lists before it parses expressions: a `<` right after an identifier
   * starts a candidate that the next `>` at the same nesting depth closes, whether that `>` stands
   * alone or is either byte of `>>` or `>>=`, the first byte of `>=`, or the end of `->`. A `;`,
   * `{`, `:` or `=` drops every pending candidate first, and `&&`, `||` or a closing bracket drops
   * those opened at its own depth or deeper. Applying it per token matches the specification's
   * code-point scan, apart from the operators noted in \ref DiscoverOpeningAngle, because literals
   * and comments are already single tokens or trivia, and the parser has consumed every earlier
   * `<` by the time a later `>` is lexed. The parser's reading of every angle bracket must agree:
   * a closed list must start at a type's template `<`, so `g(a < b, c > d)` is rejected rather
   * than parsed as two comparisons, and \ref RejectTemplateBracket, \ref ExpectTemplateStart,
   * \ref ExpectTemplateEnd and \ref ValidateTemplateStarts check the rest.
   * @param token Token just lexed.
   */
  constexpr void DiscoverTemplateToken(const Token& token) {
    const TokenKind previous = discovery_.previous;
    discovery_.previous = token.kind;
    discovery_.closedCount = 0;
    if (token.kind == TokenKind::Identifier || token.kind == TokenKind::Number) {
      return;
    }
    if (DiscoverOpeningAngle(previous, token) || DiscoverClosingAngle(token)) {
      return;
    }
    DiscoverDelimiter(token.kind);
  }

  /// Applies `<`, `<=`, `<<` and `<<=`; returns whether p token was one of them.
  /// @param previous Kind of the preceding token. @param token Current token.
  constexpr bool DiscoverOpeningAngle(TokenKind previous, const Token& token) {
    const bool afterIdentifier = previous == TokenKind::Identifier;
    switch (token.kind) {
      case TokenKind::Less:
        if (afterIdentifier) {
          PushTemplateCandidate(token.span);
        }
        return true;
      // The specification's scan reads the `=` of a `<=` that does not follow an identifier, and of
      // `<<=`, as an assignment that drops every candidate. Chromium's WGSL compiler (Tint) lexes
      // each as one operator that keeps them, and so does this compiler: where the two readings
      // differ, a later `>` closes a candidate the specification dropped and the module is
      // rejected, as Chromium rejects it.
      case TokenKind::LessEqual:
      case TokenKind::ShiftLeft:
      case TokenKind::ShiftLeftAssign: return true;
      default: return false;
    }
  }

  /// Applies `>`, `>=`, `>>`, `>>=` and `->`; returns whether p token was one of them.
  /// @param token Current token.
  constexpr bool DiscoverClosingAngle(const Token& token) {
    const uint32_t begin = token.span.begin;
    switch (token.kind) {
      case TokenKind::Greater: CloseTemplateCandidate(begin); return true;
      case TokenKind::Arrow: CloseTemplateCandidate(begin + 1); return true;
      // A `>` that closes a list leaves the following `=` to read as an assignment.
      case TokenKind::GreaterEqual:
        if (CloseTemplateCandidate(begin)) {
          ClearTemplateCandidates();
        }
        return true;
      case TokenKind::ShiftRight:
        CloseTemplateCandidate(begin);
        CloseTemplateCandidate(begin + 1);
        return true;
      case TokenKind::ShiftRightAssign:
        CloseTemplateCandidate(begin);
        if (CloseTemplateCandidate(begin + 1)) {
          ClearTemplateCandidates();
        }
        return true;
      default: return false;
    }
  }

  /// Applies brackets and the tokens that end or limit pending candidates.
  /// @param kind Current token kind.
  constexpr void DiscoverDelimiter(TokenKind kind) {
    switch (kind) {
      case TokenKind::LeftParen:
      case TokenKind::LeftBracket: ++discovery_.depth; return;
      case TokenKind::RightParen:
      case TokenKind::RightBracket:
        PopTemplateCandidatesAtDepth();
        discovery_.depth = discovery_.depth == 0 ? 0 : discovery_.depth - 1;
        return;
      case TokenKind::And:
      case TokenKind::Or: PopTemplateCandidatesAtDepth(); return;
      default: break;
    }
    if (EndsTemplateCandidates(kind)) {
      ClearTemplateCandidates();
    }
  }

  /// Returns whether p kind cannot appear inside an expression, so it drops every candidate.
  /// Compound assignments keep them, as Chromium's compiler does; see \ref DiscoverOpeningAngle.
  static constexpr bool EndsTemplateCandidates(TokenKind kind) {
    return kind == TokenKind::Semicolon || kind == TokenKind::LeftBrace ||
           kind == TokenKind::Colon || kind == TokenKind::Assign;
  }

  constexpr void PushTemplateCandidate(SourceSpan span) {
    if (discovery_.count == kMaxTemplateCandidates) {
      Fail(ErrorCode::NestingLimit, span);
      return;
    }
    discovery_.pending[discovery_.count++] =
        TemplateCandidate{static_cast<uint16_t>(span.begin), discovery_.depth};
  }

  /// Drops the innermost candidate. A type's template start dropped before it closes is recorded
  /// and fails once parsing ends, so a malformed type reports the parser's own diagnostic first.
  constexpr void DropTemplateCandidate() {
    const TemplateCandidate dropped = discovery_.pending[--discovery_.count];
    if (dropped.use == AngleUse::TemplateStart && !discovery_.droppedStart) {
      discovery_.droppedStart = true;
      discovery_.droppedStartPosition = dropped.position;
    }
  }

  constexpr void ClearTemplateCandidates() {
    while (discovery_.count > 0) {
      DropTemplateCandidate();
    }
    discovery_.depth = 0;
  }

  /// Drops the candidates at the current depth or deeper.
  constexpr void PopTemplateCandidatesAtDepth() {
    while (discovery_.count > 0 &&
           discovery_.pending[discovery_.count - 1].depth >= discovery_.depth) {
      DropTemplateCandidate();
    }
  }

  /// Closes the innermost candidate with the `>` at p position when it is at the same depth. The
  /// `<` it pairs with must be one the parser read as a type's template start.
  /// @return Whether a template list ended there.
  constexpr bool CloseTemplateCandidate(uint32_t position) {
    if (discovery_.count == 0 ||
        discovery_.pending[discovery_.count - 1].depth != discovery_.depth) {
      return false;
    }
    const TemplateCandidate closed = discovery_.pending[--discovery_.count];
    if (closed.use != AngleUse::TemplateStart) {
      Fail(ErrorCode::UnsupportedConstruct, SourceSpan{closed.position, closed.position + 1u});
    }
    discovery_.closedEnds[discovery_.closedCount++] = static_cast<uint16_t>(position);
    return true;
  }

  /// Returns whether the latest token closed a template list with its `>` at p position.
  constexpr bool ClosedTemplateAt(uint32_t position) const {
    for (uint8_t i = 0; i < discovery_.closedCount; ++i) {
      if (discovery_.closedEnds[i] == position) {
        return true;
      }
    }
    return false;
  }

  /// Returns the pending candidate for the `<` at p position, which is the innermost one when the
  /// parser reads the `<` it just lexed, or null.
  constexpr TemplateCandidate* CandidateAt(uint32_t position) {
    if (discovery_.count == 0 || discovery_.pending[discovery_.count - 1].position != position) {
      return nullptr;
    }
    return &discovery_.pending[discovery_.count - 1];
  }

  /// Records an operator's `<` as a comparison and fails when the operator or arrow token holds a
  /// `>` that closed a template list, as in `a < b >> c`.
  /// @param token Operator or arrow token, the latest token lexed.
  constexpr void RejectTemplateBracket(const Token& token) {
    if (TemplateCandidate* candidate = CandidateAt(token.span.begin);
        candidate != nullptr && token.kind == TokenKind::Less) {
      candidate->use = AngleUse::Comparison;
    }
    for (uint32_t position = token.span.begin; position < token.span.end; ++position) {
      if (ClosedTemplateAt(position)) {
        Fail(ErrorCode::UnsupportedConstruct, token.span);
        return;
      }
    }
  }

  /// Fails at the first type's template start that no `>` closed, if parsing found no error.
  constexpr void ValidateTemplateStarts() {
    while (discovery_.count > 0) {
      DropTemplateCandidate();
    }
    if (discovery_.droppedStart) {
      const uint32_t position = discovery_.droppedStartPosition;
      Fail(ErrorCode::UnsupportedConstruct, SourceSpan{position, position + 1u});
    }
  }

  /// Consumes the `<` that starts a type's template list, which must be a discovery candidate.
  constexpr void ExpectTemplateStart() {
    if (token_.kind == TokenKind::Less) {
      if (TemplateCandidate* candidate = CandidateAt(token_.span.begin); candidate != nullptr) {
        candidate->use = AngleUse::TemplateStart;
      } else {
        Fail(ErrorCode::UnsupportedConstruct, token_.span);
      }
    }
    Expect(TokenKind::Less);
  }

  /// Consumes the `>` that closes a template list, which discovery must also have found. When
  /// that `>` begins a `>>` token, as in `array<vec2<u32>>`, only its first byte closes the list
  /// and the second becomes the current `>` token. Discovery already applied both bytes, and the
  /// lexer resumes after the `>>`, so `array<vec2<vec2<f32>>>` lexes its third `>` normally.
  constexpr void ExpectTemplateEnd() {
    const bool closes = token_.kind == TokenKind::Greater || token_.kind == TokenKind::ShiftRight;
    if (closes && !ClosedTemplateAt(token_.span.begin)) {
      Fail(ErrorCode::UnsupportedConstruct, token_.span);
    }
    if (token_.kind == TokenKind::ShiftRight) {
      token_ = Token{TokenKind::Greater, SourceSpan{token_.span.begin + 1, token_.span.end},
                     token_.text.substr(1)};
      return;
    }
    Expect(TokenKind::Greater);
  }

  constexpr Token ExpectIdentifier() {
    Token result = token_;
    if (token_.kind != TokenKind::Identifier) {
      Fail(ErrorCode::UnexpectedToken, token_.span);
    } else {
      Next();
    }
    return result;
  }

  constexpr NameRef AddName(Token token) {
    if (module_.identifierByteCount + token.text.size() > ModuleLimits::kMaxIdentifierBytes) {
      Fail(ErrorCode::IdentifierLimit, token.span);
      return {};
    }
    NameRef result{module_.identifierByteCount, static_cast<uint16_t>(token.text.size())};
    for (uint16_t i = 0; i < result.length; ++i) {
      module_.identifierBytes[result.offset + i] = token.text[i];
    }
    module_.identifierByteCount += result.length;
    return result;
  }

  template <size_t N>
  static constexpr bool TextEquals(std::string_view left, const char (&right)[N]) {
    return TextEquals(left, std::string_view(right, N - 1));
  }

  static constexpr bool TextEquals(std::string_view left, std::string_view right) {
    const size_t size = left.size();
    if (size != right.size()) {
      return false;
    }
    const char* a = left.data();
    const char* b = right.data();
    for (size_t i = 0; i < size; ++i) {
      if (a[i] != b[i]) {
        return false;
      }
    }
    return true;
  }

  /// Returns the index of \p text in \p entries, or N when absent, comparing only the names in
  /// the bucket of its first byte.
  /// @param text Candidate spelling.
  /// @param entries Name table.
  /// @param buckets The table's \ref BucketNames.
  /// @param name Returns the name of one entry.
  template <typename Entry, size_t N, typename NameOf>
  static constexpr size_t FindName(std::string_view text, const Entry (&entries)[N],
                                   const NameBuckets<N>& buckets, NameOf name) {
    if (text.empty()) {
      return N;
    }
    const unsigned char first = static_cast<unsigned char>(text[0]);
    for (uint8_t i = buckets.begin[first]; i < buckets.begin[first + 1]; ++i) {
      if (TextEquals(text, name(entries[buckets.order[i]]))) {
        return buckets.order[i];
      }
    }
    return N;
  }

  constexpr bool SameName(NameRef name, Token token) const {
    if (name.length != token.text.size()) {
      return false;
    }
    return TextEquals({module_.identifierBytes.data() + name.offset, name.length}, token.text);
  }

  constexpr bool IsValidDeclarationName(Token name) const {
    if (name.kind != TokenKind::Identifier || TextEquals(name.text, "_") ||
        (name.text.size() >= 2 && name.text[0] == '_' && name.text[1] == '_')) {
      return false;
    }
    if (IsVectorTypeName(name) || IsMatrixTypeName(name)) {
      return false;
    }
    Builtin builtin;
    if (BuiltinNamed(name, &builtin)) {
      return false;
    }
    return FindName(name.text, kReservedDeclarationNames, kReservedDeclarationBuckets, kSelfName) ==
           std::size(kReservedDeclarationNames);
  }

  constexpr bool ModuleNameInUse(Token name) const {
    for (uint16_t i = 0; i < constantCount_; ++i) {
      if (SameName(module_.symbols[constantSymbols_[i]].name, name)) {
        return true;
      }
    }
    for (uint16_t i = 0; i < module_.structCount; ++i) {
      if (SameName(module_.structs[i].name, name)) {
        return true;
      }
    }
    for (uint16_t i = 0; i < module_.bindingCount; ++i) {
      if (SameName(module_.bindings[i].name, name)) {
        return true;
      }
    }
    for (uint16_t i = 0; i < module_.functionCount; ++i) {
      if (SameName(module_.functions[i].name, name)) {
        return true;
      }
    }
    return false;
  }

  constexpr void ParseLeadingAttributes(Attributes* attributes) {
    while (!failed() && token_.kind == TokenKind::At) {
      const SourceSpan atSpan = token_.span;
      Next();
      const Token name = ExpectIdentifier();
      ParseLeadingAttribute(attributes, atSpan, name);
    }
  }

  constexpr bool IsStageAttribute(Token name) const {
    return TextEquals(name.text, "compute") || TextEquals(name.text, "vertex") ||
           TextEquals(name.text, "fragment");
  }
  constexpr void ParseStageAttribute(Attributes* attributes, SourceSpan span, Token name) {
    if (attributes->compute || attributes->vertex || attributes->fragment) {
      Fail(ErrorCode::InvalidAttribute, span);
    }
    attributes->compute = TextEquals(name.text, "compute");
    attributes->vertex = TextEquals(name.text, "vertex");
    attributes->fragment = TextEquals(name.text, "fragment");
  }
  constexpr void ParseLocationAttribute(Attributes* attributes, SourceSpan span) {
    if (attributes->location != UINT32_MAX) {
      Fail(ErrorCode::InvalidAttribute, span);
    }
    Expect(TokenKind::LeftParen);
    attributes->location = ParseUnsignedNumber();
    Expect(TokenKind::RightParen);
    if (attributes->location >= 16) {
      Fail(ErrorCode::InvalidAttribute, span);
    }
  }
  constexpr void ParseInterpolationAttribute(Attributes* attributes, SourceSpan span) {
    if (attributes->flat) {
      Fail(ErrorCode::InvalidAttribute, span);
    }
    Expect(TokenKind::LeftParen);
    const auto kind = ExpectIdentifier();
    if (!TextEquals(kind.text, "flat")) {
      Fail(ErrorCode::UnsupportedConstruct, span);
    }
    Expect(TokenKind::RightParen);
    attributes->flat = true;
  }
  constexpr void ParseLeadingAttribute(Attributes* attributes, SourceSpan span, Token name) {
    if (IsStageAttribute(name)) {
      ParseStageAttribute(attributes, span, name);
    } else if (TextEquals(name.text, "location")) {
      ParseLocationAttribute(attributes, span);
    } else if (TextEquals(name.text, "interpolate")) {
      ParseInterpolationAttribute(attributes, span);
    } else if (TextEquals(name.text, "workgroup_size")) {
      ParseWorkgroupSizeAttribute(attributes, span);
    } else if (TextEquals(name.text, "group") || TextEquals(name.text, "binding")) {
      ParseBindingAttribute(attributes, span, TextEquals(name.text, "group"));
    } else if (TextEquals(name.text, "builtin")) {
      ParseBuiltinAttribute(attributes);
    } else {
      Fail(ErrorCode::UnsupportedConstruct, name.span);
    }
  }

  constexpr void ParseWorkgroupSizeAttribute(Attributes* attributes, SourceSpan span) {
    if (attributes->hasWorkgroupSize) {
      Fail(ErrorCode::InvalidAttribute, span);
    }
    Expect(TokenKind::LeftParen);
    attributes->workgroupX = ParseUnsignedNumber();
    attributes->workgroupY = 1;
    attributes->workgroupZ = 1;
    if (Match(TokenKind::Comma)) {
      attributes->workgroupY = ParseUnsignedNumber();
    }
    if (Match(TokenKind::Comma)) {
      attributes->workgroupZ = ParseUnsignedNumber();
    }
    Expect(TokenKind::RightParen);
    attributes->hasWorkgroupSize = true;
  }

  constexpr void ParseBindingAttribute(Attributes* attributes, SourceSpan span, bool group) {
    Expect(TokenKind::LeftParen);
    const uint32_t value = ParseUnsignedNumber();
    Expect(TokenKind::RightParen);
    bool& present = group ? attributes->hasGroup : attributes->hasBinding;
    uint32_t& destination = group ? attributes->group : attributes->binding;
    if (present) {
      Fail(ErrorCode::InvalidAttribute, span);
    }
    present = true;
    destination = value;
  }

  constexpr void ParseBuiltinAttribute(Attributes* attributes) {
    Expect(TokenKind::LeftParen);
    const Token value = ExpectIdentifier();
    Expect(TokenKind::RightParen);
    if (attributes->builtin != BuiltinValue::None) {
      Fail(ErrorCode::InvalidAttribute, value.span);
    }
    if (TextEquals(value.text, "global_invocation_id")) {
      attributes->builtin = BuiltinValue::GlobalInvocationId;
    } else if (TextEquals(value.text, "vertex_index")) {
      attributes->builtin = BuiltinValue::VertexIndex;
    } else if (TextEquals(value.text, "instance_index")) {
      attributes->builtin = BuiltinValue::InstanceIndex;
    } else if (TextEquals(value.text, "position")) {
      attributes->builtin = BuiltinValue::Position;
    } else {
      Fail(ErrorCode::InvalidAttribute, value.span);
    }
  }

  constexpr uint32_t ParseUnsignedNumber() {
    const Token number = token_;
    if (number.kind != TokenKind::Number) {
      Fail(ErrorCode::InvalidLiteral, number.span);
      return 0;
    }
    Next();
    uint64_t value = 0;
    for (char ch : number.text) {
      const uint32_t digit = ch >= '0' && ch <= '9' ? static_cast<uint32_t>(ch - '0') : 10;
      if (digit == 10 || value > (std::numeric_limits<uint32_t>::max() - digit) / 10) {
        Fail(ErrorCode::InvalidLiteral, number.span);
        return 0;
      }
      value = value * 10 + digit;
    }
    return static_cast<uint32_t>(value);
  }

  constexpr void ParseConstant() {
    Next();
    const Token name = ExpectIdentifier();
    Type type;
    if (Match(TokenKind::Colon)) {
      type = ParseType();
    }
    Expect(TokenKind::Assign);
    ExpressionInfo value = ParseExpression();
    Expect(TokenKind::Semicolon);
    if (type.kind != TypeKind::Void) {
      value = Materialize(value, type);
    }
    const Expression& expression = ExpressionAt(value.id);
    if (type.kind != TypeKind::Void && expression.type != type) {
      Fail(ErrorCode::TypeMismatch, name.span);
    }
    if (expression.kind != ExpressionKind::Literal) {
      Fail(ErrorCode::UnsupportedConstruct, name.span);
    }
    const ArenaId symbol = AddSymbol(SymbolKind::Constant, expression.type, name, false);
    if (symbol != kInvalidArenaId) {
      module_.symbols[symbol].constantExpression = value.id;
    }
  }

  constexpr void ParseStruct() {
    ExpectIdentifier();
    const Token name = ExpectIdentifier();
    if (!IsValidDeclarationName(name)) {
      Fail(ErrorCode::InvalidIdentifier, name.span);
    }
    if (module_.structCount == ModuleLimits::kMaxStructs) {
      Fail(ErrorCode::StructLimit, name.span);
      return;
    }
    if (ModuleNameInUse(name)) {
      Fail(ErrorCode::DuplicateName, name.span);
    }
    Struct structure;
    structure.name = AddName(name);
    structure.nameSpan = name.span;
    structure.firstMember = module_.structMemberCount;
    const ArenaId structId = module_.structCount++;
    Expect(TokenKind::LeftBrace);
    uint32_t cursor = 0;
    uint32_t maxAlignment = 1;
    while (!failed() && token_.kind != TokenKind::RightBrace) {
      ParseStructMember(&structure, &cursor, &maxAlignment);
    }
    Expect(TokenKind::RightBrace);
    if (structure.memberCount == 0) {
      Fail(ErrorCode::InvalidLayout, name.span);
      return;
    }
    structure.alignment = maxAlignment;
    structure.size = RoundUp(cursor, maxAlignment);
    module_.structs[structId] = structure;
  }

  constexpr void ParseStructMember(Struct* structure, uint32_t* cursor, uint32_t* maxAlignment) {
    Attributes attributes;
    ParseLeadingAttributes(&attributes);
    const Token name = ExpectIdentifier();
    if (attributes.nonInterface()) {
      Fail(ErrorCode::InvalidAttribute, name.span);
    }
    if (!IsValidDeclarationName(name)) {
      Fail(ErrorCode::InvalidIdentifier, name.span);
    }
    Expect(TokenKind::Colon);
    const Type type = ParseType();
    Expect(TokenKind::Comma);
    if (!ValidateStructMember(*structure, name, type)) {
      return;
    }
    if (!TypeHostShareable(type)) {
      structure->hostShareable = false;
    }
    uint32_t alignment = 0;
    uint32_t size = 0;
    if (!LayoutOf(type, &alignment, &size)) {
      Fail(ErrorCode::InvalidLayout, name.span);
      return;
    }
    const uint32_t offset = RoundUp(*cursor, alignment);
    if (size > ModuleLimits::kMaxTypeBytes || offset > ModuleLimits::kMaxTypeBytes - size) {
      Fail(ErrorCode::InvalidLayout, name.span);
      return;
    }
    *cursor = offset;
    module_.structMembers[module_.structMemberCount++] =
        StructMember{AddName(name),
                     name.span,
                     type,
                     *cursor,
                     alignment,
                     size,
                     type.kind == TypeKind::Array ? module_.arrayStride(type) : 0,
                     attributes.interface()};
    *cursor += size;
    if (alignment > *maxAlignment) {
      *maxAlignment = alignment;
    }
    ++structure->memberCount;
  }

  constexpr bool ValidateStructMember(const Struct& structure, Token name, Type type) {
    if (module_.structMemberCount == ModuleLimits::kMaxStructMembers) {
      Fail(ErrorCode::StructMemberLimit, name.span);
      return false;
    }
    for (uint16_t i = 0; i < structure.memberCount; ++i) {
      if (SameName(module_.structMembers[structure.firstMember + i].name, name)) {
        Fail(ErrorCode::DuplicateName, name.span);
        return false;
      }
    }
    if (type.kind == TypeKind::Array && type.elementKind == TypeKind::Struct) {
      Fail(ErrorCode::UnsupportedConstruct, name.span);
      return false;
    }
    if (type.kind == TypeKind::Pointer) {
      Fail(ErrorCode::InvalidPointer, name.span);
      return false;
    }
    return true;
  }

  /// Returns whether a value type may be placed in a uniform or storage buffer.
  ///
  /// `bool` has no defined buffer representation, so a structure that reaches one is function-scope
  /// only and is also emitted without explicit layout decorations.
  /// @param type Resolved value type.
  constexpr bool TypeHostShareable(Type type) const {
    if (type.kind == TypeKind::Bool) {
      return false;
    }
    if (type.kind == TypeKind::Array) {
      return TypeHostShareable(type.elementType());
    }
    if (type.kind != TypeKind::Struct) {
      return true;
    }
    return type.structId < module_.structCount && module_.structs[type.structId].hostShareable;
  }

  constexpr uint32_t RoundUp(uint32_t value, uint32_t alignment) const {
    return ((value + alignment - 1) / alignment) * alignment;
  }

  constexpr bool LayoutOf(Type type, uint32_t* alignment, uint32_t* size) const {
    *alignment = module_.typeAlignment(type);
    *size = module_.typeSize(type);
    return *alignment != 0 && *size != 0;
  }

  constexpr Type ParseType() {
    const Token name = ExpectIdentifier();
    if (Type scalar = ScalarType(name); scalar.kind != TypeKind::Void) {
      return scalar;
    }
    if (TextEquals(name.text, "array")) {
      return ParseArrayType(name);
    }
    if (TextEquals(name.text, "ptr")) {
      return ParsePointerType(name);
    }
    if (TextEquals(name.text, "sampler")) {
      return Type{TypeKind::Sampler};
    }
    if (TextEquals(name.text, "texture_2d")) {
      return ParseSampledTextureType();
    }
    if (TextEquals(name.text, "texture_storage_2d")) {
      return ParseStorageTextureType();
    }
    if (IsVectorTypeName(name)) {
      return ParseVectorType(name);
    }
    if (IsMatrixTypeName(name)) {
      return ParseMatrixType(name);
    }
    if (Type structure = NamedStructType(name); structure.kind != TypeKind::Void) {
      return structure;
    }
    Fail(ErrorCode::UnknownType, name.span);
    return {};
  }

  constexpr Type ScalarType(Token name) const {
    if (TextEquals(name.text, "bool")) {
      return Type{TypeKind::Bool};
    }
    if (TextEquals(name.text, "i32")) {
      return Type{TypeKind::I32};
    }
    if (TextEquals(name.text, "u32")) {
      return Type{TypeKind::U32};
    }
    if (TextEquals(name.text, "f32")) {
      return Type{TypeKind::F32};
    }
    return {};
  }

  constexpr uint32_t ParseArrayCount() {
    // Arithmetic precedence leaves the enclosing type's closing angle bracket unconsumed.
    ExpressionInfo count = ParseExpression(BinaryPrecedence(TokenKind::Plus));
    count = Materialize(count, Type{TypeKind::U32});
    uint32_t value = 0;
    if (ConstU32Value(count.id, &value)) {
      return value;
    }
    int32_t signedValue = 0;
    if (ConstI32Value(count.id, &signedValue) && signedValue >= 0) {
      return static_cast<uint32_t>(signedValue);
    }
    Fail(ErrorCode::InvalidConstantExpression, ExpressionAt(count.id).span);
    return 0;
  }

  constexpr Type ParseArrayType(Token name) {
    ExpectTemplateStart();
    const Type element = ParseType();
    const bool fixed = Match(TokenKind::Comma);
    const uint32_t count = fixed ? ParseArrayCount() : 0;
    ExpectTemplateEnd();
    if (fixed && element.kind == TypeKind::Struct) {
      Fail(ErrorCode::UnsupportedConstruct, name.span);
    }
    const bool elementValid = element.isNumeric() || element.kind == TypeKind::Struct;
    if (!elementValid || (fixed && (count == 0 || count > ModuleLimits::kMaxArrayElements))) {
      Fail(ErrorCode::UnknownType, name.span);
      return {};
    }
    Type array;
    array.kind = TypeKind::Array;
    array.elementKind = element.kind;
    array.elementLanes = element.lanes;
    array.structId = element.structId;
    array.arrayCount = static_cast<uint16_t>(count);
    return array;
  }

  /// Returns whether a type may be the pointee of a `ptr<function, T>`.
  /// @param type Resolved value type.
  constexpr bool IsPointee(Type type) const {
    return type.kind == TypeKind::Struct || ((type.isNumeric() || type.kind == TypeKind::Bool) &&
                                             type.lanes >= 1 && type.lanes <= 4);
  }

  /// Returns a `ptr<function, T>` type, encoding the pointee in the element fields.
  /// @param name The `ptr` token, used for the diagnostic span.
  constexpr Type ParsePointerType(Token name) {
    ExpectTemplateStart();
    const Token addressSpace = ExpectIdentifier();
    Expect(TokenKind::Comma);
    const Type pointee = ParseType();
    Token accessMode;
    if (Match(TokenKind::Comma)) {
      accessMode = ExpectIdentifier();
    }
    ExpectTemplateEnd();
    if (!TextEquals(addressSpace.text, "function")) {
      Fail(ErrorCode::InvalidPointer, addressSpace.span);
      return {};
    }
    if (!accessMode.text.empty() && !TextEquals(accessMode.text, "read_write")) {
      Fail(ErrorCode::InvalidPointer, accessMode.span);
      return {};
    }
    if (!IsPointee(pointee)) {
      Fail(ErrorCode::InvalidPointer, name.span);
      return {};
    }
    return PointerTo(pointee);
  }

  /// Returns the function-address-space pointer type addressing p pointee.
  /// @param pointee Scalar, vector or structure value type.
  constexpr Type PointerTo(Type pointee) const {
    Type result;
    result.kind = TypeKind::Pointer;
    result.elementKind = pointee.kind;
    result.elementLanes = pointee.lanes;
    result.structId = pointee.structId;
    return result;
  }

  constexpr Type ParseSampledTextureType() {
    ExpectTemplateStart();
    const Token scalar = ExpectIdentifier();
    ExpectTemplateEnd();
    if (scalar.text != "f32") {
      Fail(ErrorCode::UnknownType, scalar.span);
    }
    return Type{TypeKind::SampledTexture2d};
  }

  constexpr Type ParseStorageTextureType() {
    ExpectTemplateStart();
    const Token format = ExpectIdentifier();
    Expect(TokenKind::Comma);
    const Token access = ExpectIdentifier();
    ExpectTemplateEnd();
    Type type{TypeKind::StorageTexture2d};
    if (format.text == "rgba8unorm") {
      type.storageFormat = StorageTextureFormat::Rgba8Unorm;
    } else if (format.text != "rgba32float") {
      Fail(ErrorCode::UnknownType, format.span);
    }
    if (access.text != "write") {
      Fail(ErrorCode::UnknownType, access.span);
    }
    return type;
  }

  constexpr bool IsVectorTypeName(Token name) const {
    return (name.text.size() == 4 ||
            (name.text.size() == 5 &&
             (name.text[4] == 'f' || name.text[4] == 'i' || name.text[4] == 'u'))) &&
           name.text.substr(0, 3) == "vec" && name.text[3] >= '2' && name.text[3] <= '4';
  }

  constexpr Type ParseVectorType(Token name) {
    Type scalar;
    if (name.text.size() == 5) {
      const char suffix = name.text[4];
      scalar.kind = suffix == 'f'   ? TypeKind::F32
                    : suffix == 'i' ? TypeKind::I32
                    : suffix == 'u' ? TypeKind::U32
                                    : TypeKind::Void;
    } else {
      ExpectTemplateStart();
      scalar = ParseType();
      ExpectTemplateEnd();
    }
    if (scalar.lanes != 1 || (scalar.kind != TypeKind::Bool && !scalar.isNumeric())) {
      Fail(ErrorCode::UnknownType, name.span);
    }
    scalar.lanes = static_cast<uint8_t>(name.text[3] - '0');
    return scalar;
  }

  constexpr bool IsMatrixTypeName(Token name) const {
    return (name.text.size() == 6 || (name.text.size() == 7 && name.text[6] == 'f')) &&
           name.text.substr(0, 3) == "mat" && name.text[3] >= '2' && name.text[3] <= '4' &&
           name.text[4] == 'x' && name.text[5] >= '2' && name.text[5] <= '4';
  }

  constexpr Type ParseMatrixType(Token name) {
    if (name.text.size() == 7) {
      if (name.text[6] != 'f') {
        Fail(ErrorCode::UnknownType, name.span);
      }
    } else {
      ExpectTemplateStart();
      const Type scalar = ParseType();
      ExpectTemplateEnd();
      if (scalar != Type{TypeKind::F32}) {
        Fail(ErrorCode::UnknownType, name.span);
      }
    }
    Type result{TypeKind::Matrix};
    result.columns = uint8_t(name.text[3] - '0');
    result.rows = uint8_t(name.text[5] - '0');
    return result;
  }

  constexpr Type NamedStructType(Token name) const {
    if (currentFunctionId_ < module_.functionCount && HasFunctionScopeSymbol(name)) {
      return {};
    }
    for (uint16_t i = 0; i < module_.structCount; ++i) {
      if (SameName(module_.structs[i].name, name)) {
        return Type{TypeKind::Struct, 1, i};
      }
    }
    return {};
  }

  constexpr void ParseBinding(const Attributes& attributes) {
    const SourceSpan begin = token_.span;
    ExpectIdentifier();
    Token addressSpace;
    Token accessMode;
    ParseBindingAddressSpace(&addressSpace, &accessMode);
    const Token name = ExpectIdentifier();
    if (!IsValidDeclarationName(name)) {
      Fail(ErrorCode::InvalidIdentifier, name.span);
    }
    Expect(TokenKind::Colon);
    const Type type = ParseType();
    Expect(TokenKind::Semicolon);
    if (!TypeHostShareable(type)) {
      Fail(ErrorCode::InvalidLayout, name.span);
      return;
    }
    if (!BindingAttributesValid(attributes)) {
      Fail(ErrorCode::InvalidAttribute, begin);
      return;
    }
    const BindingKind kind = ResolveBindingKind(addressSpace, accessMode, type, name);
    if (failed()) {
      return;
    }
    if (kind == BindingKind::Uniform) {
      ValidateUniformType(type, name.span);
    }
    if (!BindingWithinLimits(attributes, name)) {
      return;
    }
    InsertBinding(attributes, kind, type, name);
  }

  constexpr bool UniformMemberFits(const StructMember& member, uint32_t next) const {
    return member.type.kind != TypeKind::Struct ||
           (member.offset % 16 == 0 && next >= member.offset + RoundUp(member.size, 16));
  }

  constexpr void ValidateUniformType(Type type, SourceSpan span, uint16_t depth = 0) {
    if (depth >= ModuleLimits::kMaxNesting) {
      Fail(ErrorCode::NestingLimit, span);
      return;
    }
    if (type.kind == TypeKind::Matrix && type.rows == 2) {
      Fail(ErrorCode::UnsupportedConstruct, span);
    }
    if (type.kind == TypeKind::Array) {
      if (module_.arrayStride(type) % 16 != 0) {
        Fail(ErrorCode::UnsupportedConstruct, span);
      }
      ValidateUniformType(type.elementType(), span, depth + 1);
    }
    if (type.kind != TypeKind::Struct) {
      return;
    }
    const auto& structure = module_.structs[type.structId];
    for (uint16_t i = 0; i < structure.memberCount; ++i) {
      const auto& member = module_.structMembers[structure.firstMember + i];
      ValidateUniformType(member.type, member.nameSpan, depth + 1);
      const uint32_t next = i + 1 < structure.memberCount
                                ? module_.structMembers[structure.firstMember + i + 1].offset
                                : UINT32_MAX;
      if (!UniformMemberFits(member, next)) {
        Fail(ErrorCode::UnsupportedConstruct, member.nameSpan);
      }
    }
  }

  constexpr void ParseBindingAddressSpace(Token* addressSpace, Token* accessMode) {
    if (token_.kind != TokenKind::Less) {
      return;
    }
    ExpectTemplateStart();
    *addressSpace = ExpectIdentifier();
    if (Match(TokenKind::Comma)) {
      *accessMode = ExpectIdentifier();
    }
    ExpectTemplateEnd();
  }

  constexpr bool BindingAttributesValid(const Attributes& attributes) const {
    return attributes.hasGroup && attributes.hasBinding && !attributes.compute &&
           !attributes.hasWorkgroupSize && !attributes.vertex && !attributes.fragment &&
           !attributes.interface().present();
  }

  constexpr BindingKind ResolveBindingKind(Token addressSpace, Token accessMode, Type type,
                                           Token name) {
    if (TextEquals(addressSpace.text, "uniform") && accessMode.text.empty() &&
        type.kind == TypeKind::Struct) {
      return BindingKind::Uniform;
    } else if (TextEquals(addressSpace.text, "storage") && TextEquals(accessMode.text, "read") &&
               (type.kind == TypeKind::Struct ||
                (type.kind == TypeKind::Array && type.arrayCount == 0))) {
      return BindingKind::ReadOnlyStorage;
    } else if (addressSpace.text.empty() && type.kind == TypeKind::Sampler) {
      return BindingKind::Sampler;
    } else if (addressSpace.text.empty() && type.kind == TypeKind::SampledTexture2d) {
      return BindingKind::SampledTexture;
    } else if (addressSpace.text.empty() && type.kind == TypeKind::StorageTexture2d) {
      return BindingKind::StorageTexture;
    }
    Fail(ErrorCode::InvalidBinding, name.span);
    return BindingKind::Uniform;
  }

  /// Rejects a binding index the GPU runtime would refuse, so an accepted module never reflects a
  /// bind group layout entry no device can bind. Narrower per-backend argument-table sizes are
  /// enforced by the projection that assigns those slots, not here. The single-group restriction
  /// is this frontend's own profile: the runtime allows several bind groups, and the emitted
  /// projections assume one.
  /// @param attributes Parsed attributes of the declaration. @param name Declaration name token.
  constexpr bool BindingWithinLimits(const Attributes& attributes, Token name) {
    if (attributes.group != 0 || attributes.binding >= gpu::kMaxBindings) {
      Fail(ErrorCode::InvalidBinding, name.span);
      return false;
    }
    if (module_.bindingCount == ModuleLimits::kMaxBindings) {
      Fail(ErrorCode::BindingLimit, name.span);
      return false;
    }
    return true;
  }

  constexpr void InsertBinding(const Attributes& attributes, BindingKind kind, Type type,
                               Token name) {
    if (ModuleNameInUse(name)) {
      Fail(ErrorCode::DuplicateName, name.span);
    }
    for (uint16_t i = 0; i < module_.bindingCount; ++i) {
      const Binding& existing = module_.bindings[i];
      if (existing.group == attributes.group && existing.binding == attributes.binding) {
        Fail(ErrorCode::DuplicateBinding, name.span);
      }
      if (SameName(existing.name, name)) {
        Fail(ErrorCode::DuplicateName, name.span);
      }
    }
    const ArenaId symbolId = AddSymbol(SymbolKind::Binding, type, name, false);
    const ArenaId bindingId = module_.bindingCount;
    module_.bindings[module_.bindingCount++] = Binding{
        kind, type, AddName(name), name.span, attributes.group, attributes.binding, symbolId};
    if (symbolId != kInvalidArenaId) {
      module_.symbols[symbolId].bindingId = bindingId;
    }
  }

  constexpr void ParseFunction(const Attributes& attributes) {
    const SourceSpan fnSpan = token_.span;
    ExpectIdentifier();
    const Token name = ExpectIdentifier();
    if (!IsValidDeclarationName(name)) {
      Fail(ErrorCode::InvalidIdentifier, name.span);
    }
    if (module_.functionCount == ModuleLimits::kMaxFunctions) {
      Fail(ErrorCode::FunctionLimit, name.span);
      return;
    }
    if (ModuleNameInUse(name)) {
      Fail(ErrorCode::DuplicateName, name.span);
    }
    Function function = MakeFunction(name, attributes);
    if (!FunctionAttributesValid(attributes)) {
      Fail(ErrorCode::InvalidAttribute, fnSpan);
    }
    const ArenaId functionId = module_.functionCount++;
    module_.functions[functionId] = function;
    PushScope();
    ParseFunctionParameters(&function);
    ParseFunctionReturnType(&function, name);
    const BlockInfo body = ParseFunctionBody(function.returnType, functionId);
    function.firstStatement = body.first;
    function.resourceMask = module_.functions[functionId].resourceMask;
    function.hasLocalArrays = module_.functions[functionId].hasLocalArrays;
    ValidateCompletedFunction(function, name, body.alwaysTerminates);
    module_.functions[functionId] = function;
    PopScope();
  }

  constexpr Function MakeFunction(Token name, const Attributes& attributes) {
    Function function;
    function.name = AddName(name);
    function.nameSpan = name.span;
    function.stage = attributes.compute    ? Stage::Compute
                     : attributes.vertex   ? Stage::Vertex
                     : attributes.fragment ? Stage::Fragment
                                           : Stage::None;
    function.workgroupSize = {attributes.workgroupX, attributes.workgroupY, attributes.workgroupZ};
    return function;
  }

  constexpr bool FunctionAttributesValid(const Attributes& attributes) const {
    if (attributes.compute != attributes.hasWorkgroupSize || attributes.hasGroup ||
        attributes.hasBinding || attributes.interface().present()) {
      return false;
    }
    if (!attributes.compute) {
      return true;
    }
    // A declared workgroup size reaches compute pipeline creation verbatim, so the per-dimension
    // and total-invocation caps are the runtime's, not a shape the frontend picks.
    return attributes.workgroupX > 0 && attributes.workgroupY > 0 && attributes.workgroupZ > 0 &&
           attributes.workgroupX <= gpu::kMaxComputeWorkgroupSizeXY &&
           attributes.workgroupY <= gpu::kMaxComputeWorkgroupSizeXY &&
           attributes.workgroupZ <= gpu::kMaxComputeWorkgroupSizeZ &&
           static_cast<uint64_t>(attributes.workgroupX) * attributes.workgroupY *
                   attributes.workgroupZ <=
               gpu::kMaxComputeInvocationsPerWorkgroup;
  }

  constexpr void ParseFunctionParameters(Function* function) {
    Expect(TokenKind::LeftParen);
    function->firstParameter = module_.symbolCount;
    while (!failed() && token_.kind != TokenKind::RightParen) {
      ParseFunctionParameter(function);
      if (!Match(TokenKind::Comma)) {
        break;
      }
    }
    Expect(TokenKind::RightParen);
  }

  constexpr void ParseFunctionParameter(Function* function) {
    if (function->parameterCount >= Expression::kMaxOperands) {
      Fail(ErrorCode::UnsupportedConstruct, token_.span);
      return;
    }
    Attributes attributes;
    ParseLeadingAttributes(&attributes);
    const Token name = ExpectIdentifier();
    if (!IsValidDeclarationName(name)) {
      Fail(ErrorCode::InvalidIdentifier, name.span);
    }
    Expect(TokenKind::Colon);
    const Type type = ParseType();
    if (function->stage == Stage::Compute && type.kind == TypeKind::Struct) {
      Fail(ErrorCode::UnsupportedConstruct, name.span);
    }
    if (type.kind == TypeKind::Pointer && function->stage != Stage::None) {
      Fail(ErrorCode::InvalidPointer, name.span);
    }
    if (attributes.nonInterface() || (!IsValueType(type) && type.kind != TypeKind::Pointer) ||
        (function->stage == Stage::None && attributes.interface().present())) {
      Fail(ErrorCode::InvalidAttribute, name.span);
    }
    const ArenaId symbol = AddSymbol(SymbolKind::Parameter, type, name, false);
    if (symbol != kInvalidArenaId) {
      module_.symbols[symbol].builtin = attributes.builtin;
      module_.symbols[symbol].location = attributes.location;
      module_.symbols[symbol].flat = attributes.flat;
    }
    ++function->parameterCount;
  }

  constexpr bool IsValueType(Type type) const {
    return type.isNumeric() || type.kind == TypeKind::Bool || type.kind == TypeKind::Matrix ||
           type.kind == TypeKind::Struct;
  }

  constexpr void ParseFunctionReturnType(Function* function, Token name) {
    Attributes attributes;
    if (token_.kind == TokenKind::Arrow) {
      RejectTemplateBracket(token_);
    }
    if (Match(TokenKind::Arrow)) {
      ParseLeadingAttributes(&attributes);
      function->returnType = ParseType();
      function->returnInterface = attributes.interface();
    }
    if (attributes.nonInterface() ||
        (function->stage == Stage::None && attributes.interface().present())) {
      Fail(ErrorCode::InvalidAttribute, name.span);
    }
    if (function->returnType.kind == TypeKind::Pointer) {
      Fail(ErrorCode::InvalidPointer, name.span);
    }
    if (function->returnType.kind != TypeKind::Void && !IsValueType(function->returnType)) {
      Fail(ErrorCode::UnsupportedConstruct, name.span);
    }
    if (function->stage == Stage::Compute && function->returnType.kind != TypeKind::Void) {
      Fail(ErrorCode::InvalidReturn, name.span);
    }
  }

  constexpr BlockInfo ParseFunctionBody(Type returnType, ArenaId functionId) {
    const Type previousReturnType = currentFunctionReturnType_;
    const ArenaId previousFunctionId = currentFunctionId_;
    currentFunctionReturnType_ = returnType;
    currentFunctionId_ = functionId;
    const BlockInfo body = ParseBlock();
    currentFunctionReturnType_ = previousReturnType;
    currentFunctionId_ = previousFunctionId;
    return body;
  }

  constexpr void ValidateCompletedFunction(Function& function, Token name, bool alwaysTerminates) {
    if (function.returnType.kind != TypeKind::Void && !alwaysTerminates) {
      Fail(ErrorCode::MissingReturn, name.span);
    }
    if (function.stage == Stage::None) {
      return;
    }
    function.firstInput = module_.interfaceVariableCount;
    uint32_t inputLocations = 0;
    uint32_t inputBuiltins = 0;
    for (uint16_t i = 0; i < function.parameterCount; ++i) {
      const Symbol& symbol = SymbolAt(function.firstParameter + i);
      ValidateInterfaceType(function.stage, true, symbol.type,
                            {symbol.builtin, symbol.location, symbol.flat}, symbol.nameSpan,
                            symbol.name, function.firstParameter + i, &inputLocations,
                            &inputBuiltins);
    }
    function.inputCount = module_.interfaceVariableCount - function.firstInput;
    function.firstOutput = module_.interfaceVariableCount;
    uint32_t outputLocations = 0;
    uint32_t outputBuiltins = 0;
    if (function.returnType.kind != TypeKind::Void) {
      ValidateInterfaceType(function.stage, false, function.returnType, function.returnInterface,
                            name.span, function.name, kInvalidArenaId, &outputLocations,
                            &outputBuiltins);
    }
    function.outputCount = module_.interfaceVariableCount - function.firstOutput;
    if (function.stage == Stage::Vertex &&
        !(outputBuiltins & (1u << uint32_t(BuiltinValue::Position)))) {
      Fail(ErrorCode::InvalidAttribute, name.span);
    }
  }

  constexpr void ValidateInterfaceType(Stage stage, bool input, Type type,
                                       InterfaceDecoration decoration, SourceSpan span,
                                       NameRef name, ArenaId symbol, uint32_t* locations,
                                       uint32_t* builtins) {
    if (type.kind == TypeKind::Struct) {
      if (decoration.present()) {
        Fail(ErrorCode::InvalidAttribute, span);
      }
      const Struct& structure = module_.structs[type.structId];
      for (uint16_t i = 0; i < structure.memberCount; ++i) {
        const StructMember& member = module_.structMembers[structure.firstMember + i];
        ValidateInterfaceLeaf(stage, input, member.type, member.interface, member.nameSpan,
                              locations, builtins);
        AddInterfaceVariable({member.name, member.type, member.interface, symbol,
                              ArenaId(structure.firstMember + i)},
                             member.nameSpan);
      }
    } else {
      ValidateInterfaceLeaf(stage, input, type, decoration, span, locations, builtins);
      AddInterfaceVariable({name, type, decoration, symbol, kInvalidArenaId}, span);
    }
  }

  constexpr void AddInterfaceVariable(InterfaceVariable variable, SourceSpan span) {
    if (failed()) {
      return;
    }
    if (module_.interfaceVariableCount == ModuleLimits::kMaxInterfaceVariables) {
      Fail(ErrorCode::InvalidAttribute, span);
      return;
    }
    module_.interfaceVariables[module_.interfaceVariableCount++] = variable;
  }

  constexpr bool ValidLocationInterpolation(Stage stage, bool input, Type type, bool flat) const {
    const bool interstage =
        (stage == Stage::Vertex && !input) || (stage == Stage::Fragment && input);
    if (interstage) {
      return type.kind == TypeKind::F32 || flat;
    }
    if (flat) {
      return false;
    }
    // A vertex attribute is fetched from a buffer rather than interpolated, so an integer
    // attribute carries no interpolation qualifier. A fragment output is written to a color
    // attachment, and every render target format this runtime accepts is float.
    if (stage == Stage::Vertex && input) {
      return type.kind == TypeKind::F32 || type.kind == TypeKind::U32 || type.kind == TypeKind::I32;
    }
    return type.kind == TypeKind::F32;
  }

  constexpr void ValidateLocation(Stage stage, bool input, Type type,
                                  InterfaceDecoration decoration, SourceSpan span,
                                  uint32_t* locations) {
    if (decoration.location >= 16 || decoration.builtin != BuiltinValue::None ||
        stage == Stage::Compute || !type.isNumeric() ||
        (*locations & (1u << decoration.location))) {
      Fail(ErrorCode::InvalidAttribute, span);
      return;
    }
    if (!ValidLocationInterpolation(stage, input, type, decoration.flat)) {
      Fail(ErrorCode::InvalidAttribute, span);
    }
    *locations |= 1u << decoration.location;
  }

  constexpr void ValidateInterfaceLeaf(Stage stage, bool input, Type type,
                                       InterfaceDecoration decoration, SourceSpan span,
                                       uint32_t* locations, uint32_t* builtins) {
    if (decoration.location != UINT32_MAX) {
      ValidateLocation(stage, input, type, decoration, span, locations);
      return;
    }
    if (decoration.flat) {
      Fail(ErrorCode::InvalidAttribute, span);
    }
    const uint32_t bit = 1u << uint32_t(decoration.builtin);
    bool valid = false;
    switch (decoration.builtin) {
      case BuiltinValue::GlobalInvocationId:
        valid = stage == Stage::Compute && input && type == Type{TypeKind::U32, 3};
        break;
      case BuiltinValue::VertexIndex:
      case BuiltinValue::InstanceIndex:
        valid = stage == Stage::Vertex && input && type == Type{TypeKind::U32};
        break;
      case BuiltinValue::Position:
        valid = type == Type{TypeKind::F32, 4} &&
                ((stage == Stage::Vertex && !input) || (stage == Stage::Fragment && input));
        break;
      case BuiltinValue::None: break;
    }
    if (!valid || (*builtins & bit)) {
      Fail(ErrorCode::InvalidAttribute, span);
    }
    *builtins |= bit;
  }

  constexpr ArenaId AddSymbol(SymbolKind kind, Type type, Token name, bool mutableValue) {
    if (!IsValidDeclarationName(name)) {
      Fail(ErrorCode::InvalidIdentifier, name.span);
      return kInvalidArenaId;
    }
    if (kind == SymbolKind::Constant && ModuleNameInUse(name)) {
      Fail(ErrorCode::DuplicateName, name.span);
      return kInvalidArenaId;
    }
    if (module_.symbolCount == ModuleLimits::kMaxSymbols ||
        activeCount_ == ModuleLimits::kMaxSymbols) {
      Fail(ErrorCode::SymbolLimit, name.span);
      return kInvalidArenaId;
    }
    for (uint16_t i = scopeStarts_[scopeDepth_ - 1]; i < activeCount_; ++i) {
      const Symbol& existing = module_.symbols[activeSymbols_[i]];
      if (SameName(existing.name, name)) {
        Fail(ErrorCode::DuplicateName, name.span);
      }
    }
    const ArenaId id = module_.symbolCount++;
    if (kind == SymbolKind::Constant) {
      constantSymbols_[constantCount_++] = id;
    }
    module_.symbols[id] = Symbol{kind, type, AddName(name), name.span, mutableValue};
    activeSymbols_[activeCount_++] = id;
    symbolUpperBounds_[id] = std::numeric_limits<int32_t>::max();
    return id;
  }

  constexpr bool HasFunctionScopeSymbol(Token name) const {
    if (scopeDepth_ < 2) {
      return false;
    }
    for (uint16_t i = activeCount_; i > scopeStarts_[1]; --i) {
      if (SameName(module_.symbols[activeSymbols_[i - 1]].name, name)) {
        return true;
      }
    }
    return false;
  }

  constexpr void PushScope() {
    if (scopeDepth_ == ModuleLimits::kMaxNesting) {
      Fail(ErrorCode::NestingLimit, token_.span);
      return;
    }
    scopeStarts_[scopeDepth_++] = activeCount_;
  }

  constexpr void PopScope() {
    if (scopeDepth_ != 0) {
      activeCount_ = scopeStarts_[--scopeDepth_];
    }
  }

  constexpr ArenaId ResolveSymbol(Token name) {
    for (uint16_t i = activeCount_; i > 0; --i) {
      const ArenaId id = activeSymbols_[i - 1];
      if (SameName(module_.symbols[id].name, name)) {
        return id;
      }
    }
    Fail(ErrorCode::UnknownName, name.span);
    return kInvalidArenaId;
  }

  constexpr BlockInfo ParseBlock() {
    BlockInfo block;
    Expect(TokenKind::LeftBrace);
    PushScope();
    while (!failed() && token_.kind != TokenKind::RightBrace) {
      if (block.alwaysTerminates) {
        Fail(ErrorCode::UnreachableStatement, token_.span);
        break;
      }
      bool returns = false;
      const ArenaId statement = ParseStatement(&returns);
      AppendToBlock(&block, statement);
      block.alwaysTerminates = returns;
    }
    Expect(TokenKind::RightBrace);
    PopScope();
    return block;
  }

  constexpr void AppendToBlock(BlockInfo* block, ArenaId statement) {
    if (statement == kInvalidArenaId) {
      return;
    }
    if (block->first == kInvalidArenaId) {
      block->first = statement;
    }
    if (block->last != kInvalidArenaId) {
      module_.statements[block->last].next = statement;
    }
    block->last = statement;
  }

  constexpr ArenaId ParseStatement(bool* alwaysTerminates) {
    *alwaysTerminates = false;
    if (MatchIdentifier("let") || MatchIdentifier("var")) {
      const bool mutableValue = TextEquals(token_.text, "var");
      return ParseDeclaration(mutableValue, true);
    }
    if (MatchIdentifier("if")) {
      return ParseIf(alwaysTerminates);
    }
    if (MatchIdentifier("for")) {
      return ParseFor();
    }
    if (MatchIdentifier("loop")) {
      return ParseLoop();
    }
    if (MatchIdentifier("while")) {
      return ParseWhile();
    }
    if (MatchIdentifier("continuing")) {
      Fail(ErrorCode::InvalidLoop, token_.span);
      return kInvalidArenaId;
    }
    if (MatchIdentifier("switch")) {
      return ParseSwitch(alwaysTerminates);
    }
    if (MatchIdentifier("return")) {
      return ParseReturnStatement(alwaysTerminates);
    }
    if (MatchIdentifier("break") || MatchIdentifier("continue") || MatchIdentifier("discard")) {
      return ParseControlStatement(alwaysTerminates);
    }
    if (MatchIdentifier("textureStore")) {
      return ParseTextureStore();
    }
    return ParseAssignmentStatement();
  }

  constexpr ArenaId ParseSwitchLabel(Type selector, bool* isDefault) {
    if (MatchIdentifier("case")) {
      Next();
    } else if (!MatchIdentifier("default")) {
      Fail(ErrorCode::UnexpectedToken, token_.span);
      return kInvalidArenaId;
    }
    *isDefault = MatchIdentifier("default");
    if (*isDefault) {
      Next();
      return kInvalidArenaId;
    }
    const auto value = Materialize(ParseExpression(), selector);
    Expression& label = ExpressionAt(value.id);
    if (label.type != selector) {
      Fail(ErrorCode::TypeMismatch, label.span);
    }
    uint32_t bits = 0;
    int32_t signedValue = 0;
    if (selector.kind == TypeKind::I32 && ConstI32Value(value.id, &signedValue)) {
      bits = std::bit_cast<uint32_t>(signedValue);
    } else if (selector.kind != TypeKind::U32 || !ConstU32Value(value.id, &bits)) {
      Fail(ErrorCode::InvalidConstantExpression, label.span);
    }
    label = Expression{ExpressionKind::Literal, selector, label.span, {}, 0, bits};
    return value.id;
  }

  constexpr bool DuplicateSwitchLabel(ArenaId first, ArenaId label) const {
    for (ArenaId clause = first; clause != kInvalidArenaId;
         clause = module_.statements[clause].next) {
      const ArenaId other = module_.statements[clause].expression;
      if (other != kInvalidArenaId &&
          module_.expressions[other].payload == module_.expressions[label].payload) {
        return true;
      }
    }
    return false;
  }

  constexpr bool ParseSwitchClause(Type type, BlockInfo* clauses, bool* hasDefault) {
    const SourceSpan clauseSpan = token_.span;
    const bool caseClause = MatchIdentifier("case");
    bool isDefault = false;
    const ArenaId label = ParseSwitchLabel(type, &isDefault);
    if (isDefault) {
      if (*hasDefault) {
        Fail(ErrorCode::InvalidSwitch, clauseSpan);
      }
      *hasDefault = true;
    } else if (!failed() && DuplicateSwitchLabel(clauses->first, label)) {
      Fail(ErrorCode::InvalidSwitch, clauseSpan);
    }
    if (Match(TokenKind::Comma)) {
      if (!caseClause) {
        Fail(ErrorCode::InvalidSwitch, clauseSpan);
      } else if (token_.kind != TokenKind::LeftBrace && token_.kind != TokenKind::Colon) {
        Fail(ErrorCode::UnsupportedConstruct, token_.span);
      }
    }
    Match(TokenKind::Colon);
    const BlockInfo body = ParseBlock();
    Statement clause{StatementKind::Case, clauseSpan};
    clause.expression = label;
    clause.firstBody = body.first;
    clause.alwaysTerminates = body.alwaysTerminates;
    AppendToBlock(clauses, AddStatement(clause));
    return body.alwaysTerminates;
  }

  constexpr ArenaId ParseSwitch(bool* alwaysTerminates) {
    const SourceSpan begin = token_.span;
    Next();
    const auto raw = ParseExpression();
    const auto selector = Materialize(raw, DefaultType(ExpressionAt(raw.id).type));
    const Type type = ExpressionAt(selector.id).type;
    if (type.lanes != 1 || (type.kind != TypeKind::I32 && type.kind != TypeKind::U32)) {
      Fail(ErrorCode::InvalidSwitch, begin);
    }
    if (switchDepth_ == ModuleLimits::kMaxNesting) {
      Fail(ErrorCode::NestingLimit, begin);
      return kInvalidArenaId;
    }
    const uint16_t depth = switchDepth_++;
    switchLoopDepth_[depth] = loopDepth_;
    switchBreakSeen_[depth] = false;
    Expect(TokenKind::LeftBrace);
    BlockInfo clauses;
    bool hasDefault = false;
    bool allTerminate = true;
    while (!failed() && token_.kind != TokenKind::RightBrace) {
      allTerminate &= ParseSwitchClause(type, &clauses, &hasDefault);
    }
    const auto end = Expect(TokenKind::RightBrace).span;
    if (clauses.first == kInvalidArenaId || !hasDefault) {
      Fail(ErrorCode::InvalidSwitch, begin);
    }
    *alwaysTerminates = hasDefault && allTerminate && !switchBreakSeen_[depth];
    --switchDepth_;
    Statement statement{StatementKind::Switch, {begin.begin, end.end}};
    statement.expression = selector.id;
    statement.firstBody = clauses.first;
    statement.alwaysTerminates = *alwaysTerminates;
    return AddStatement(statement);
  }

  constexpr ArenaId ParseReturnStatement(bool* alwaysTerminates) {
    const SourceSpan begin = token_.span;
    Next();
    ArenaId value = kInvalidArenaId;
    if (token_.kind != TokenKind::Semicolon) {
      value = Materialize(ParseExpression(), currentFunctionReturnType_).id;
    }
    Expect(TokenKind::Semicolon);
    if ((currentFunctionReturnType_.kind == TypeKind::Void) != (value == kInvalidArenaId) ||
        (value != kInvalidArenaId && ExpressionAt(value).type != currentFunctionReturnType_)) {
      Fail(ErrorCode::InvalidReturn, begin);
    }
    *alwaysTerminates = true;
    return AddStatement(
        Statement{StatementKind::Return, begin, kInvalidArenaId, kInvalidArenaId, value});
  }

  constexpr ArenaId ParseControlStatement(bool* alwaysTerminates) {
    const Token keyword = token_;
    const StatementKind kind = TextEquals(keyword.text, "break")      ? StatementKind::Break
                               : TextEquals(keyword.text, "continue") ? StatementKind::Continue
                                                                      : StatementKind::Discard;
    if (kind == StatementKind::Discard) {
      ValidateDiscard(keyword);
    } else {
      const bool exitsSwitch = kind == StatementKind::Break && switchDepth_ > 0 &&
                               loopDepth_ == switchLoopDepth_[switchDepth_ - 1];
      if (exitsSwitch) {
        switchBreakSeen_[switchDepth_ - 1] = true;
      } else if (loopDepth_ == 0) {
        Fail(ErrorCode::InvalidLoop, keyword.span);
      } else if (kind == StatementKind::Break) {
        loopBreakSeen_[loopDepth_ - 1] = true;
      }
    }
    Next();
    Expect(TokenKind::Semicolon);
    *alwaysTerminates = kind != StatementKind::Discard;
    return AddStatement(Statement{kind, keyword.span});
  }

  constexpr void ValidateDiscard(Token keyword) {
    if (currentFunctionId_ == kInvalidArenaId ||
        (module_.functions[currentFunctionId_].stage != Stage::Fragment &&
         module_.functions[currentFunctionId_].stage != Stage::None)) {
      Fail(ErrorCode::UnsupportedConstruct, keyword.span);
    }
  }

  /// Returns whether an expression tree contains a call, which a compound assignment would
  /// evaluate twice.
  /// @param id Expression to inspect. @param depth Current recursion depth.
  constexpr bool ContainsCall(ArenaId id, uint16_t depth = 0) const {
    if (!HasExpression(id) || depth >= ModuleLimits::kMaxNesting) {
      return depth != 0;
    }
    const Expression& node = ExpressionAt(id);
    if (node.kind == ExpressionKind::FunctionCall || node.kind == ExpressionKind::BuiltinCall) {
      return true;
    }
    for (uint8_t i = 0; i < node.operandCount; ++i) {
      if (ContainsCall(node.operands[i], depth + 1)) {
        return true;
      }
    }
    return false;
  }

  /// Returns whether p kind is the `<<` or `>>` operator.
  static constexpr bool IsShiftToken(TokenKind kind) {
    return kind == TokenKind::ShiftLeft || kind == TokenKind::ShiftRight;
  }

  /// Returns the binary operator a compound assignment token applies, or End for any other token.
  /// @param kind Token after an assignment target.
  static constexpr TokenKind CompoundOperator(TokenKind kind) {
    switch (kind) {
      case TokenKind::PlusAssign: return TokenKind::Plus;
      case TokenKind::MinusAssign: return TokenKind::Minus;
      case TokenKind::ShiftLeftAssign: return TokenKind::ShiftLeft;
      case TokenKind::ShiftRightAssign: return TokenKind::ShiftRight;
      default: return TokenKind::End;
    }
  }

  /// Parses `target op= value;` for `+`, `-`, `<<` and `>>` as the equivalent assignment of
  /// `target op value`, so integer wrapping, amount masking and lowering match the spelled-out
  /// form exactly.
  /// @param target Already-parsed assignment target. @param begin Target location.
  constexpr ArenaId ParseCompoundAssignment(ExpressionInfo target, SourceSpan begin) {
    Token arithmetic = token_;
    arithmetic.kind = CompoundOperator(token_.kind);
    RejectTemplateBracket(token_);
    Next();
    const Type targetType = ExpressionAt(target.id).type;
    // A shift amount is u32 whatever the target's type; the shift checks its lane count.
    const ExpressionInfo value = Materialize(
        ParseExpression(), IsShiftToken(arithmetic.kind) ? Type{TypeKind::U32} : targetType);
    Expect(TokenKind::Semicolon);
    if (!target.mutableLvalue) {
      Fail(ErrorCode::ImmutableAssignment, begin);
    }
    // The target is re-evaluated for the read, so a call inside it would run twice.
    if (ContainsCall(target.id)) {
      Fail(ErrorCode::UnsupportedConstruct, begin);
    }
    ExpressionInfo read = target;
    read.ungroupedBinary = 0;
    const ExpressionInfo combined = MakeBinary(arithmetic, read, value);
    if (ExpressionAt(combined.id).type != targetType) {
      Fail(ErrorCode::TypeMismatch, begin);
    }
    return AddStatement(Statement{StatementKind::Assign, begin, kInvalidArenaId, kInvalidArenaId,
                                  target.id, combined.id});
  }

  /// Parses `helper(args);`, the only statement form that evaluates an expression for its writes
  /// through pointer parameters rather than for a value.
  /// @param call Already-parsed expression. @param begin Expression location.
  constexpr ArenaId ParseCallStatement(ExpressionInfo call, SourceSpan begin) {
    Expect(TokenKind::Semicolon);
    const Expression& node = ExpressionAt(call.id);
    if (node.kind != ExpressionKind::FunctionCall || node.type.kind != TypeKind::Void) {
      Fail(ErrorCode::InvalidCall, begin);
      return kInvalidArenaId;
    }
    Statement statement{StatementKind::Call, begin};
    statement.expression = call.id;
    return AddStatement(statement);
  }

  constexpr ArenaId ParseAssignmentStatement() {
    const ExpressionInfo target = ParseExpression();
    const SourceSpan begin = ExpressionAt(target.id).span;
    if (token_.kind == TokenKind::Semicolon) {
      return ParseCallStatement(target, begin);
    }
    if (CompoundOperator(token_.kind) != TokenKind::End) {
      return ParseCompoundAssignment(target, begin);
    }
    Expect(TokenKind::Assign);
    const ExpressionInfo value = Materialize(ParseExpression(), ExpressionAt(target.id).type);
    Expect(TokenKind::Semicolon);
    if (!target.mutableLvalue) {
      Fail(ErrorCode::ImmutableAssignment, begin);
    }
    if (target.id != kInvalidArenaId && value.id != kInvalidArenaId &&
        ExpressionAt(target.id).type != ExpressionAt(value.id).type) {
      Fail(ErrorCode::TypeMismatch, begin);
    }
    return AddStatement(Statement{StatementKind::Assign, begin, kInvalidArenaId, kInvalidArenaId,
                                  target.id, value.id});
  }

  constexpr ArenaId ParseDeclaration(bool mutableValue, bool semicolon) {
    const SourceSpan begin = token_.span;
    Next();
    const Token name = ExpectIdentifier();
    Type declared;
    bool hasDeclared = false;
    if (Match(TokenKind::Colon)) {
      declared = ParseType();
      hasDeclared = true;
      if (declared.kind == TypeKind::Array && !IsLocalArray(declared)) {
        Fail(ErrorCode::UnsupportedConstruct, name.span);
      }
    }
    ExpressionInfo initializer = ParseInitializer(mutableValue, hasDeclared, declared, name);
    if (semicolon) {
      Expect(TokenKind::Semicolon);
    }
    initializer = Materialize(
        initializer, hasDeclared ? declared : DefaultType(ExpressionAt(initializer.id).type));
    if (!hasDeclared) {
      declared = ExpressionAt(initializer.id).type;
    }
    ValidateLocalType(declared, initializer, name.span);
    if (IsLocalArray(declared) && currentFunctionId_ < module_.functionCount) {
      module_.functions[currentFunctionId_].hasLocalArrays = true;
    }
    const ArenaId symbol = AddLocalSymbol(mutableValue, declared, name, initializer);
    return AddStatement(
        Statement{StatementKind::Declaration, begin, kInvalidArenaId, symbol, initializer.id});
  }

  constexpr ExpressionInfo ParseInitializer(bool mutableValue, bool hasDeclared, Type declared,
                                            Token name) {
    if (mutableValue && hasDeclared && token_.kind == TokenKind::Semicolon) {
      return AddExpression(Expression{ExpressionKind::Zero, declared, name.span}, false,
                           kInvalidArenaId, std::numeric_limits<int32_t>::max());
    }
    Expect(TokenKind::Assign);
    return ParseExpression();
  }

  constexpr void ValidateLocalType(Type declared, ExpressionInfo initializer, SourceSpan span) {
    if (declared.kind == TypeKind::Pointer) {
      Fail(ErrorCode::InvalidPointer, span);
    }
    if (!IsValueType(declared) && !IsLocalArray(declared)) {
      Fail(ErrorCode::UnsupportedConstruct, span);
    }
    if (initializer.id != kInvalidArenaId && declared != ExpressionAt(initializer.id).type) {
      Fail(ErrorCode::TypeMismatch, span);
    }
  }

  constexpr ArenaId AddLocalSymbol(bool mutableValue, Type type, Token name,
                                   ExpressionInfo initializer) {
    const ArenaId symbol =
        AddSymbol(mutableValue ? SymbolKind::Var : SymbolKind::Let, type, name, mutableValue);
    if (symbol != kInvalidArenaId && type.kind == TypeKind::I32 &&
        initializer.i32UpperBound != std::numeric_limits<int32_t>::max()) {
      symbolUpperBounds_[symbol] = initializer.i32UpperBound;
    }
    return symbol;
  }

  constexpr ArenaId ParseIf(bool* alwaysTerminates) {
    if (conditionalDepth_ == ModuleLimits::kMaxNesting) {
      Fail(ErrorCode::NestingLimit, token_.span);
      return kInvalidArenaId;
    }
    ++conditionalDepth_;
    const ArenaId result = ParseIfImpl(alwaysTerminates);
    --conditionalDepth_;
    return result;
  }

  constexpr ArenaId ParseIfImpl(bool* alwaysTerminates) {
    const SourceSpan begin = token_.span;
    Next();
    Expect(TokenKind::LeftParen);
    const ExpressionInfo condition = ParseExpression();
    Expect(TokenKind::RightParen);
    if (ExpressionAt(condition.id).type != Type{TypeKind::Bool}) {
      Fail(ErrorCode::InvalidCondition, ExpressionAt(condition.id).span);
    }
    const BlockInfo body = ParseBlock();
    BlockInfo elseBody;
    bool hasElse = false;
    if (MatchIdentifier("else")) {
      Next();
      if (MatchIdentifier("if")) {
        const ArenaId nested = ParseIf(&elseBody.alwaysTerminates);
        AppendToBlock(&elseBody, nested);
      } else {
        elseBody = ParseBlock();
      }
      hasElse = true;
    }
    *alwaysTerminates = hasElse && body.alwaysTerminates && elseBody.alwaysTerminates;
    return AddStatement(Statement{StatementKind::If, begin, kInvalidArenaId, kInvalidArenaId,
                                  condition.id, kInvalidArenaId, kInvalidArenaId, body.first,
                                  elseBody.first});
  }

  /// Enters a loop body, bounding loop nesting and resetting this level's break record.
  /// @param span Loop keyword location used for a nesting diagnostic.
  constexpr bool EnterLoop(SourceSpan span) {
    if (loopDepth_ >= ModuleLimits::kMaxLoopDepth) {
      Fail(ErrorCode::NestingLimit, span);
      return false;
    }
    loopBreakSeen_[loopDepth_++] = false;
    return true;
  }

  /// Leaves a loop body and reports whether a `break` targeted it.
  constexpr bool ExitLoop() {
    if (loopDepth_ == 0) {
      return false;
    }
    return loopBreakSeen_[--loopDepth_];
  }

  constexpr ArenaId ParseLoop() {
    const SourceSpan begin = token_.span;
    Next();
    if (!EnterLoop(begin)) {
      return kInvalidArenaId;
    }
    const BlockInfo body = ParseBlock();
    // A `loop` has no condition, so only a `break` can reach the statement after it.
    if (!ExitLoop()) {
      Fail(ErrorCode::InvalidLoop, begin);
    }
    Statement statement{StatementKind::Loop, begin};
    statement.firstBody = body.first;
    return AddStatement(statement);
  }

  constexpr ArenaId ParseWhile() {
    const SourceSpan begin = token_.span;
    Next();
    Expect(TokenKind::LeftParen);
    const ExpressionInfo condition = ParseExpression();
    Expect(TokenKind::RightParen);
    if (ExpressionAt(condition.id).type != Type{TypeKind::Bool}) {
      Fail(ErrorCode::InvalidCondition, ExpressionAt(condition.id).span);
    }
    if (!EnterLoop(begin)) {
      return kInvalidArenaId;
    }
    const BlockInfo body = ParseBlock();
    ExitLoop();
    Statement statement{StatementKind::While, begin};
    statement.expression = condition.id;
    statement.firstBody = body.first;
    return AddStatement(statement);
  }

  constexpr ArenaId ParseFor() {
    const SourceSpan begin = token_.span;
    Next();
    Expect(TokenKind::LeftParen);
    PushScope();
    if (!MatchIdentifier("var")) {
      Fail(ErrorCode::InvalidLoop, token_.span);
    }
    const ArenaId init = ParseDeclaration(true, true);
    const ArenaId loopSymbol = StatementAt(init).symbolId;
    const ExpressionInfo condition = ParseExpression();
    Expect(TokenKind::Semicolon);
    const ExpressionInfo target = ParseExpression();
    Expect(TokenKind::Assign);
    const ExpressionInfo value = ParseExpression();
    const SourceSpan continuingSpan = ExpressionAt(target.id).span;
    const ArenaId continuing =
        AddStatement(Statement{StatementKind::Assign, continuingSpan, kInvalidArenaId,
                               kInvalidArenaId, target.id, value.id});
    Expect(TokenKind::RightParen);
    bool valid = target.mutableLvalue && target.rootSymbol == loopSymbol &&
                 IsFiniteIncrementLoop(condition, loopSymbol, value, target.id);
    if (!EnterLoop(begin)) {
      PopScope();
      return kInvalidArenaId;
    }
    const BlockInfo body = ParseBlock();
    ExitLoop();
    PopScope();
    if (!valid) {
      Fail(ErrorCode::InvalidLoop, begin);
    }
    return AddStatement(Statement{StatementKind::For, begin, kInvalidArenaId, kInvalidArenaId,
                                  condition.id, kInvalidArenaId, kInvalidArenaId, body.first,
                                  kInvalidArenaId, init, continuing});
  }

  constexpr bool IsFiniteIncrementLoop(ExpressionInfo condition, ArenaId symbol,
                                       ExpressionInfo value, ArenaId target) const {
    if (condition.id == kInvalidArenaId || value.id == kInvalidArenaId ||
        target == kInvalidArenaId) {
      return false;
    }
    const Expression& comparison = ExpressionAt(condition.id);
    if (comparison.kind != ExpressionKind::Binary ||
        (static_cast<BinaryOp>(comparison.payload) != BinaryOp::Le &&
         static_cast<BinaryOp>(comparison.payload) != BinaryOp::Lt) ||
        comparison.operands[0] == kInvalidArenaId || comparison.operands[1] == kInvalidArenaId ||
        expressionRoots_[comparison.operands[0]] != symbol) {
      return false;
    }
    const Expression& increment = ExpressionAt(value.id);
    return increment.kind == ExpressionKind::Binary &&
           static_cast<BinaryOp>(increment.payload) == BinaryOp::Add &&
           expressionRoots_[increment.operands[0]] == symbol &&
           ExpressionAt(increment.operands[1]).kind == ExpressionKind::Literal &&
           (ExpressionAt(increment.operands[1]).type == Type{TypeKind::I32} ||
            ExpressionAt(increment.operands[1]).type == Type{TypeKind::U32}) &&
           (ExpressionAt(increment.operands[1]).type.kind == TypeKind::I32
                ? std::bit_cast<int32_t>(ExpressionAt(increment.operands[1]).payload) > 0
                : ExpressionAt(increment.operands[1]).payload > 0);
  }

  constexpr ArenaId ParseTextureStore() {
    const SourceSpan begin = token_.span;
    Next();
    Expect(TokenKind::LeftParen);
    const ExpressionInfo texture = ParseExpression();
    Expect(TokenKind::Comma);
    const ExpressionInfo coordinate = ParseExpression();
    Expect(TokenKind::Comma);
    const ExpressionInfo value = ParseExpression();
    Expect(TokenKind::RightParen);
    Expect(TokenKind::Semicolon);
    if (currentFunctionId_ == kInvalidArenaId ||
        module_.functions[currentFunctionId_].stage != Stage::Compute) {
      Fail(ErrorCode::UnsupportedConstruct, begin);
    }
    if (ExpressionAt(texture.id).type.kind != TypeKind::StorageTexture2d ||
        ExpressionAt(coordinate.id).type != Type{TypeKind::I32, 2} ||
        ExpressionAt(value.id).type != Type{TypeKind::F32, 4}) {
      Fail(ErrorCode::InvalidCall, begin);
    }
    return AddStatement(Statement{StatementKind::TextureStore, begin, kInvalidArenaId,
                                  kInvalidArenaId, texture.id, coordinate.id, value.id});
  }

  constexpr ExpressionInfo ParseExpression(uint8_t precedence = 0) {
    if (expressionDepth_ == ModuleLimits::kMaxNesting) {
      Fail(ErrorCode::NestingLimit, token_.span);
      return ErrorExpression(token_.span);
    }
    ++expressionDepth_;
    const ExpressionInfo result = ParseExpressionImpl(precedence);
    --expressionDepth_;
    return result;
  }

  constexpr ExpressionInfo ParseExpressionImpl(uint8_t precedence) {
    ExpressionInfo lhs = ParseUnary();
    while (HasBinaryOperator(precedence)) {
      const Token op = token_;
      RejectTemplateBracket(op);
      const uint8_t nextPrecedence = BinaryPrecedence(op.kind) + 1;
      Next();
      const ExpressionInfo rhs = ParseBinaryOperand(op.kind, nextPrecedence);
      lhs = MakeBinary(op, lhs, rhs);
    }
    return lhs;
  }

  constexpr bool HasBinaryOperator(uint8_t precedence) const {
    return !failed() && BinaryPrecedence(token_.kind) >= precedence &&
           BinaryPrecedence(token_.kind) != 0;
  }

  constexpr ExpressionInfo ParseBinaryOperand(TokenKind op, uint8_t precedence) {
    const ExpressionInfo result = ParseExpression(precedence);
    return result;
  }

  constexpr uint8_t BinaryPrecedence(TokenKind kind) const {
    switch (kind) {
      case TokenKind::Or: return 1;
      case TokenKind::And: return 2;
      case TokenKind::BitAnd:
      case TokenKind::Equal:
      case TokenKind::NotEqual: return 3;
      case TokenKind::Less:
      case TokenKind::LessEqual:
      case TokenKind::Greater:
      case TokenKind::GreaterEqual: return 4;
      default: return ShiftAndArithmeticPrecedence(kind);
    }
  }

  constexpr uint8_t ShiftAndArithmeticPrecedence(TokenKind kind) const {
    switch (kind) {
      case TokenKind::ShiftLeft:
      case TokenKind::ShiftRight: return 5;
      case TokenKind::Plus:
      case TokenKind::Minus: return 6;
      case TokenKind::Star:
      case TokenKind::Slash:
      case TokenKind::Percent: return 7;
      default: return 0;
    }
  }

  constexpr bool IsUnaryOperator(TokenKind kind) const {
    return kind == TokenKind::Minus || kind == TokenKind::Not || kind == TokenKind::BitAnd ||
           kind == TokenKind::Star;
  }

  /// Returns `&localVar`. Only a whole function-scope `var` has a stable address in this profile,
  /// so resource variables, immutable bindings, members and array elements are rejected.
  /// @param op The `&` token. @param operand Parsed operand.
  constexpr ExpressionInfo MakeAddressOf(Token op, ExpressionInfo operand) {
    const Expression& value = ExpressionAt(operand.id);
    const Type pointee = value.type;
    if (value.kind != ExpressionKind::Symbol || !operand.mutableLvalue ||
        !HasSymbol(operand.rootSymbol) || SymbolAt(operand.rootSymbol).kind != SymbolKind::Var ||
        !IsPointee(pointee)) {
      Fail(ErrorCode::InvalidPointer, op.span);
      return ErrorExpression(op.span);
    }
    return AddExpression(
        Expression{ExpressionKind::AddressOf, PointerTo(pointee),
                   SourceSpan{op.span.begin, value.span.end}, Operands(operand.id), 1, 0},
        false, operand.rootSymbol, std::numeric_limits<int32_t>::max());
  }

  /// Returns `*pointer`, an assignable value in the function address space.
  /// @param op The `*` token. @param operand Parsed operand.
  constexpr ExpressionInfo MakeDereference(Token op, ExpressionInfo operand) {
    const Expression& value = ExpressionAt(operand.id);
    if (value.type.kind != TypeKind::Pointer) {
      Fail(ErrorCode::InvalidPointer, op.span);
      return ErrorExpression(op.span);
    }
    return AddExpression(
        Expression{ExpressionKind::Deref, value.type.elementType(),
                   SourceSpan{op.span.begin, value.span.end}, Operands(operand.id), 1, 0},
        true, operand.rootSymbol, std::numeric_limits<int32_t>::max());
  }

  constexpr ExpressionInfo ParseUnary() {
    if (IsUnaryOperator(token_.kind)) {
      const Token op = token_;
      Next();
      if (unaryDepth_ == ModuleLimits::kMaxNesting) {
        Fail(ErrorCode::NestingLimit, op.span);
        return ErrorExpression(op.span);
      }
      ++unaryDepth_;
      const ExpressionInfo operand = ParseUnary();
      --unaryDepth_;
      if (op.kind == TokenKind::BitAnd) {
        return MakeAddressOf(op, operand);
      }
      if (op.kind == TokenKind::Star) {
        return MakeDereference(op, operand);
      }
      const Type type = ExpressionAt(operand.id).type;
      ExpressionInfo result;
      if (type.isAbstract()) {
        result = NegateAbstract(op, operand);
        RecordNegatedFold(op, operand, result);
      } else {
        if (!ValidUnaryType(op.kind, type)) {
          Fail(ErrorCode::TypeMismatch, op.span);
        }
        ValidateUnaryConstant(op, type, operand.id);
        result = AddExpression(
            Expression{ExpressionKind::Unary, type,
                       SourceSpan{op.span.begin, ExpressionAt(operand.id).span.end},
                       Operands(operand.id), 1,
                       static_cast<uint32_t>(op.kind == TokenKind::Minus ? UnaryOp::Negate
                                                                         : UnaryOp::Not)},
            false, kInvalidArenaId, operand.i32UpperBound);
      }
      result.syntax = SourceSpan{op.span.begin, SyntaxOf(operand).end};
      return result;
    }
    return ParsePostfix();
  }

  constexpr bool ValidUnaryType(TokenKind op, Type type) const {
    if (op == TokenKind::Minus) {
      return type.isNumeric() && type.kind != TypeKind::U32;
    }
    return type == Type{TypeKind::Bool};
  }

  constexpr void ValidateUnaryConstant(Token op, Type type, ArenaId operand) {
    if (op.kind != TokenKind::Minus || type != Type{TypeKind::I32} || !IsConstantSyntax(operand)) {
      return;
    }
    int32_t value = 0;
    if (!ConstI32Value(operand, &value) || value == std::numeric_limits<int32_t>::min()) {
      Fail(ErrorCode::InvalidConstantExpression, op.span);
    }
  }

  constexpr ExpressionInfo ParsePostfix() {
    ExpressionInfo value = ParsePrimary();
    while (!failed() && (token_.kind == TokenKind::Dot || token_.kind == TokenKind::LeftBracket)) {
      if (Match(TokenKind::LeftBracket)) {
        value = ParseArrayIndex(value);
      } else {
        Match(TokenKind::Dot);
        value = ParseMemberAccess(value);
      }
    }
    return value;
  }

  struct IndexConstant {
    int32_t signedValue = 0;
    uint32_t unsignedValue = 0;
    bool hasSigned = false;
    bool hasUnsigned = false;
  };

  constexpr bool ValidIndexTypes(Type base, Type index) const {
    return (base.kind == TypeKind::Array || base.kind == TypeKind::Matrix) && index.lanes == 1 &&
           (index.kind == TypeKind::I32 || index.kind == TypeKind::U32);
  }

  constexpr bool IndexOutsideRange(const IndexConstant& value, uint32_t count) const {
    if (value.hasSigned) {
      return value.signedValue < 0 || (count != 0 && uint32_t(value.signedValue) >= count);
    }
    return value.hasUnsigned && count != 0 && value.unsignedValue >= count;
  }

  constexpr void ValidateIndexConstant(Type base, ArenaId index, const IndexConstant& value) {
    const bool known = value.hasSigned || value.hasUnsigned;
    const uint32_t count = base.kind == TypeKind::Matrix ? base.columns : base.arrayCount;
    if (base.kind == TypeKind::Matrix && !known) {
      Fail(ErrorCode::UnsupportedConstruct, ExpressionAt(index).span);
    }
    if ((IsConstantSyntax(index) && !known) || IndexOutsideRange(value, count)) {
      Fail(ErrorCode::InvalidConstantExpression, ExpressionAt(index).span);
    }
  }

  constexpr bool ArrayValueNeedsStorage(ExpressionInfo value) const {
    if (value.rootSymbol == kInvalidArenaId ||
        SymbolAt(value.rootSymbol).kind != SymbolKind::Binding) {
      return true;
    }
    ArenaId id = value.id;
    for (uint16_t depth = 0; depth < 128 && id < module_.expressionCount; ++depth) {
      const Expression& node = module_.expressions[id];
      if (node.kind == ExpressionKind::Index) {
        const Type base = ExpressionAt(node.operands[0]).type;
        if (base.kind == TypeKind::Array && base.arrayCount == 0) {
          return true;
        }
      }
      if (node.operandCount == 0) {
        return false;
      }
      id = node.operands[0];
    }
    return true;
  }

  constexpr ExpressionInfo ParseArrayIndex(ExpressionInfo value) {
    ExpressionInfo index = ParseExpression();
    index = Materialize(index, DefaultType(ExpressionAt(index.id).type));
    const SourceSpan end = token_.span;
    Expect(TokenKind::RightBracket);
    const Type base = ExpressionAt(value.id).type;
    if (base.kind == TypeKind::Array && base.arrayCount > 0 &&
        currentFunctionId_ < module_.functionCount && ArrayValueNeedsStorage(value)) {
      module_.functions[currentFunctionId_].hasLocalArrays = true;
    }
    const Type indexType = ExpressionAt(index.id).type;
    if (!ValidIndexTypes(base, indexType)) {
      Fail(ErrorCode::TypeMismatch, end);
      return ErrorExpression(end);
    }
    IndexConstant constant;
    constant.hasSigned = ConstI32Value(index.id, &constant.signedValue);
    constant.hasUnsigned = ConstU32Value(index.id, &constant.unsignedValue);
    ValidateIndexConstant(base, index.id, constant);
    return AddExpression(
        Expression{
            ExpressionKind::Index,
            base.kind == TypeKind::Matrix ? Type{TypeKind::F32, base.rows} : base.elementType(),
            SourceSpan{ExpressionAt(value.id).span.begin, end.end}, Operands(value.id, index.id), 2,
            base.kind == TypeKind::Matrix
                ? (constant.hasSigned ? uint32_t(constant.signedValue) : constant.unsignedValue)
                : 0},
        value.mutableLvalue && IsLocalArray(base), value.rootSymbol,
        std::numeric_limits<int32_t>::max());
  }

  constexpr ExpressionInfo ParseMemberAccess(ExpressionInfo value) {
    const Token member = ExpectIdentifier();
    const Type base = ExpressionAt(value.id).type;
    if (base.kind == TypeKind::Struct) {
      ArenaId memberId = kInvalidArenaId;
      const Struct& structure = module_.structs[base.structId];
      for (uint16_t i = 0; i < structure.memberCount; ++i) {
        const ArenaId candidate = structure.firstMember + i;
        if (SameName(module_.structMembers[candidate].name, member)) {
          memberId = candidate;
        }
      }
      if (memberId == kInvalidArenaId) {
        Fail(ErrorCode::UnknownName, member.span);
        return ErrorExpression(member.span);
      }
      value =
          AddExpression(Expression{ExpressionKind::Member, module_.structMembers[memberId].type,
                                   SourceSpan{ExpressionAt(value.id).span.begin, member.span.end},
                                   Operands(value.id), 1, memberId},
                        value.mutableLvalue, value.rootSymbol, std::numeric_limits<int32_t>::max());
    } else {
      uint32_t encoding = 0;
      if (!ParseSwizzle(member, base, &encoding)) {
        Fail(ErrorCode::TypeMismatch, member.span);
      }
      const uint8_t lanes = static_cast<uint8_t>(encoding >> 8);
      Type type = base;
      type.lanes = lanes;
      value = AddExpression(
          Expression{ExpressionKind::Swizzle, type,
                     SourceSpan{ExpressionAt(value.id).span.begin, member.span.end},
                     Operands(value.id), 1, encoding},
          value.mutableLvalue && lanes == 1, value.rootSymbol, std::numeric_limits<int32_t>::max());
    }
    return value;
  }

  constexpr bool ParseSwizzle(Token text, Type base, uint32_t* encoding) const {
    if ((base.kind != TypeKind::Bool && !base.isNumeric()) || base.lanes < 2 || text.text.empty() ||
        text.text.size() > 4) {
      return false;
    }
    const bool rgba =
        text.text[0] == 'r' || text.text[0] == 'g' || text.text[0] == 'b' || text.text[0] == 'a';
    const std::string_view alphabet = rgba ? "rgba" : "xyzw";
    uint32_t result = uint32_t(text.text.size()) << 8;
    for (uint32_t i = 0; i < text.text.size(); ++i) {
      const size_t lane = alphabet.find(text.text[i]);
      if (lane >= base.lanes) {
        return false;
      }
      result |= uint32_t(lane) << (i * 2);
    }
    *encoding = result;
    return true;
  }

  constexpr ExpressionInfo ParsePrimary() {
    if (token_.kind == TokenKind::Number) {
      return ParseLiteral();
    }
    const Token open = token_;
    if (Match(TokenKind::LeftParen)) {
      return ParseParenthesizedExpression(open);
    }
    const Token name = ExpectIdentifier();
    if (failed()) {
      return ErrorExpression(name.span);
    }
    return ParseNamedPrimary(name);
  }

  /// Parses the rest of a parenthesized expression whose `(` was p open.
  constexpr ExpressionInfo ParseParenthesizedExpression(Token open) {
    ExpressionInfo result = ParseExpression();
    const Token close = token_;
    Expect(TokenKind::RightParen);
    result.ungroupedBinary = 0;
    result.syntax = SourceSpan{open.span.begin, close.span.end};
    return result;
  }

  /// Returns the complete source of p info, including the parentheses of a parenthesized
  /// expression and of a unary operand, which node spans leave out.
  constexpr SourceSpan SyntaxOf(const ExpressionInfo& info) const {
    return info.syntax.empty() ? ExpressionAt(info.id).span : info.syntax;
  }

  constexpr ExpressionInfo ParseNamedPrimary(Token name) {
    if (TextEquals(name.text, "true") || TextEquals(name.text, "false")) {
      return ParseBoolLiteral(name);
    }
    if (TextEquals(name.text, "array")) {
      const Type type = ParseArrayType(name);
      Expect(TokenKind::LeftParen);
      return ParseArrayConstruction(name, type);
    }
    if (IsVectorTypeName(name)) {
      const Type type = ParseVectorType(name);
      Expect(TokenKind::LeftParen);
      return ParseConstruction(name, type);
    }
    if (IsMatrixTypeName(name)) {
      const Type type = ParseMatrixType(name);
      Expect(TokenKind::LeftParen);
      return ParseMatrixConstruction(name, type);
    }
    if (Match(TokenKind::LeftParen)) {
      return ParseCallOrConversion(name);
    }
    return ParseSymbolReference(name);
  }

  constexpr ExpressionInfo ParseBoolLiteral(Token name) {
    return AddExpression(Expression{ExpressionKind::Literal, Type{TypeKind::Bool}, name.span,
                                    Operands(), 0, TextEquals(name.text, "true") ? 1u : 0u},
                         false, kInvalidArenaId, std::numeric_limits<int32_t>::max());
  }

  constexpr ExpressionInfo ParseCallOrConversion(Token name) {
    if (name.text != "i32" && name.text != "u32" && name.text != "f32") {
      return ParseCall(name);
    }
    const Type type = TextEquals(name.text, "i32")   ? Type{TypeKind::I32}
                      : TextEquals(name.text, "u32") ? Type{TypeKind::U32}
                                                     : Type{TypeKind::F32};
    const ExpressionInfo value = Materialize(ParseExpression(), type);
    Expect(TokenKind::RightParen);
    const Type valueType = ExpressionAt(value.id).type;
    if (!valueType.isNumeric() || valueType.lanes != 1) {
      Fail(ErrorCode::TypeMismatch, name.span);
    }
    if (IsConstantSyntax(value.id) && valueType.kind != type.kind) {
      Fail(ErrorCode::InvalidConstantExpression, name.span);
    }
    return AddExpression(Expression{ExpressionKind::Convert, type,
                                    SourceSpan{name.span.begin, ExpressionAt(value.id).span.end},
                                    Operands(value.id), 1, 0},
                         false, kInvalidArenaId, value.i32UpperBound);
  }

  constexpr ExpressionInfo ParseSymbolReference(Token name) {
    const ArenaId symbol = ResolveSymbol(name);
    if (symbol == kInvalidArenaId) {
      return ErrorExpression(name.span);
    }
    const Symbol& resolved = SymbolAt(symbol);
    if (resolved.kind == SymbolKind::Constant) {
      Expression constant = ExpressionAt(resolved.constantExpression);
      constant.span = name.span;
      return AddExpression(constant, false, kInvalidArenaId, std::numeric_limits<int32_t>::max());
    }
    if (resolved.kind == SymbolKind::Binding && currentFunctionId_ < module_.functionCount) {
      module_.functions[currentFunctionId_].resourceMask |= 1u << resolved.bindingId;
    }
    return AddExpression(
        Expression{ExpressionKind::Symbol, resolved.type, name.span, Operands(), 0, symbol},
        resolved.mutableValue, symbol, symbolUpperBounds_[symbol]);
  }

  constexpr bool IsLocalArray(Type type) const {
    return type.kind == TypeKind::Array && type.arrayCount > 0 && type.elementType().isNumeric();
  }

  constexpr ExpressionInfo ParseArrayConstruction(Token name, Type type) {
    if (currentFunctionId_ >= module_.functionCount) {
      Fail(ErrorCode::UnsupportedConstruct, name.span);
    } else {
      module_.functions[currentFunctionId_].hasLocalArrays = true;
    }
    std::array<ArenaId, Expression::kMaxOperands> operands = Operands();
    uint8_t count = 0;
    if (!IsLocalArray(type)) {
      Fail(ErrorCode::UnsupportedConstruct, name.span);
    }
    if (token_.kind != TokenKind::RightParen) {
      do {
        if (count == operands.size()) {
          Fail(ErrorCode::InvalidCall, token_.span);
          break;
        }
        const auto value = Materialize(ParseExpression(), type.elementType());
        if (ExpressionAt(value.id).type != type.elementType()) {
          Fail(ErrorCode::TypeMismatch, ExpressionAt(value.id).span);
        }
        operands[count++] = value.id;
      } while (Match(TokenKind::Comma) && token_.kind != TokenKind::RightParen);
    }
    const auto end = Expect(TokenKind::RightParen).span;
    if (count == 0) {
      return AddExpression(Expression{ExpressionKind::Zero, type, {name.span.begin, end.end}},
                           false, kInvalidArenaId, INT32_MAX);
    }
    if (count != type.arrayCount) {
      Fail(ErrorCode::InvalidCall, name.span);
    }
    return AddExpression(
        Expression{ExpressionKind::Construct, type, {name.span.begin, end.end}, operands, count},
        false, kInvalidArenaId, INT32_MAX);
  }

  constexpr ExpressionInfo ParseMatrixConstruction(Token name, Type type) {
    std::array<ArenaId, Expression::kMaxOperands> operands = Operands();
    uint8_t count = 0;
    if (token_.kind != TokenKind::RightParen) {
      do {
        if (count == operands.size()) {
          Fail(ErrorCode::InvalidCall, token_.span);
          break;
        }
        operands[count++] = ParseExpression().id;
      } while (Match(TokenKind::Comma) && token_.kind != TokenKind::RightParen);
    }
    const SourceSpan end = Expect(TokenKind::RightParen).span;
    if (count == 0) {
      return AddExpression(Expression{ExpressionKind::Zero, type, {name.span.begin, end.end}},
                           false, kInvalidArenaId, std::numeric_limits<int32_t>::max());
    }
    bool valid = count == 1 && ExpressionAt(operands[0]).type == type;
    if (count == type.columns) {
      valid = true;
      for (uint8_t i = 0; i < count; ++i) {
        valid &= ExpressionAt(operands[i]).type == Type{TypeKind::F32, type.rows};
      }
    }
    if (!valid) {
      Fail(ErrorCode::InvalidCall, name.span);
    }
    return AddExpression(
        Expression{ExpressionKind::Construct, type, {name.span.begin, end.end}, operands, count},
        false, kInvalidArenaId, std::numeric_limits<int32_t>::max());
  }

  constexpr uint8_t ParseArguments(
      std::array<ExpressionInfo, Expression::kMaxOperands>& arguments) {
    uint8_t count = 0;
    if (token_.kind != TokenKind::RightParen) {
      do {
        if (count == arguments.size()) {
          Fail(ErrorCode::InvalidCall, token_.span);
          break;
        }
        arguments[count++] = ParseExpression();
      } while (Match(TokenKind::Comma) && token_.kind != TokenKind::RightParen);
    }
    return count;
  }

  constexpr uint8_t MaterializeVectorComponents(
      std::array<ExpressionInfo, Expression::kMaxOperands>& arguments, Type type, uint8_t count,
      bool& valid) {
    uint8_t components = 0;
    valid = type.lanes >= 2 && type.isNumeric();
    for (uint8_t i = 0; i < count; ++i) {
      arguments[i] = Materialize(arguments[i], Type{type.kind});
      const Type argumentType = ExpressionAt(arguments[i].id).type;
      valid = valid && argumentType.kind == type.kind;
      components += argumentType.lanes;
    }
    return components;
  }

  constexpr ExpressionInfo ParseConstruction(Token constructor, Type type) {
    std::array<ExpressionInfo, Expression::kMaxOperands> arguments;
    const uint8_t count = ParseArguments(arguments);
    const SourceSpan end = token_.span;
    Expect(TokenKind::RightParen);
    bool valid = false;
    const uint8_t components = MaterializeVectorComponents(arguments, type, count, valid);
    const Type firstArgumentType = count == 0 ? Type{} : ExpressionAt(arguments[0].id).type;
    const bool scalarOrComponentConstruction =
        valid && (components == type.lanes || (count == 1 && firstArgumentType.lanes == 1));
    const bool vectorConversion =
        count == 1 && firstArgumentType.isNumeric() && firstArgumentType.lanes == type.lanes;
    valid = scalarOrComponentConstruction || vectorConversion;
    if (!valid) {
      Fail(ErrorCode::InvalidCall, constructor.span);
    }
    std::array<ArenaId, Expression::kMaxOperands> operands = Operands();
    for (uint8_t i = 0; i < count; ++i) {
      operands[i] = arguments[i].id;
    }
    return AddExpression(Expression{ExpressionKind::Construct, type,
                                    SourceSpan{constructor.span.begin, end.end}, operands, count},
                         false, kInvalidArenaId, std::numeric_limits<int32_t>::max());
  }

  constexpr ExpressionInfo ParseStructConstruction(Token name, Type type) {
    if (!IsValueType(type) || currentFunctionId_ >= module_.functionCount) {
      Fail(ErrorCode::UnsupportedConstruct, name.span);
      return ErrorExpression(name.span);
    }
    std::array<ExpressionInfo, Expression::kMaxOperands> arguments;
    const uint8_t count = ParseArguments(arguments);
    const auto end = Expect(TokenKind::RightParen).span;
    if (count == 0) {
      return AddExpression(Expression{ExpressionKind::Zero, type, {name.span.begin, end.end}},
                           false, kInvalidArenaId, INT32_MAX);
    }
    const Struct& structure = module_.structs[type.structId];
    if (count != structure.memberCount) {
      Fail(ErrorCode::InvalidCall, name.span);
      return ErrorExpression(name.span);
    }
    std::array<ArenaId, Expression::kMaxOperands> operands = Operands();
    for (uint8_t i = 0; i < count; ++i) {
      const Type member = module_.structMembers[structure.firstMember + i].type;
      arguments[i] = Materialize(arguments[i], member);
      if (ExpressionAt(arguments[i].id).type != member) {
        Fail(ErrorCode::TypeMismatch, name.span);
      }
      operands[i] = arguments[i].id;
    }
    return AddExpression(
        Expression{ExpressionKind::Construct, type, {name.span.begin, end.end}, operands, count},
        false, kInvalidArenaId, INT32_MAX);
  }

  constexpr ExpressionInfo ParseCall(Token name) {
    if (currentFunctionId_ < module_.functionCount && HasFunctionScopeSymbol(name)) {
      Fail(ErrorCode::InvalidCall, name.span);
      return ErrorExpression(name.span);
    }
    for (uint16_t i = 0; i < module_.structCount; ++i) {
      if (SameName(module_.structs[i].name, name)) {
        return ParseStructConstruction(name, Type{TypeKind::Struct, 1, i});
      }
    }
    std::array<ExpressionInfo, Expression::kMaxOperands> arguments;
    const uint8_t count = ParseArguments(arguments);
    const SourceSpan end = token_.span;
    Expect(TokenKind::RightParen);
    std::array<ArenaId, Expression::kMaxOperands> operands = Operands();
    for (uint8_t i = 0; i < count; ++i) {
      operands[i] = arguments[i].id;
    }
    Builtin builtin;
    if (BuiltinNamed(name, &builtin)) {
      return ParseBuiltinCall(name, end, builtin, arguments, operands, count);
    }
    return ParseFunctionCall(name, end, arguments, operands, count);
  }

  constexpr void MarkSampledTexture(Builtin builtin, ExpressionInfo argument, SourceSpan span) {
    if (builtin == Builtin::TextureSample || builtin == Builtin::TextureSampleLevel) {
      const auto& texture = ExpressionAt(argument.id);
      if (texture.kind != ExpressionKind::Symbol || texture.payload >= module_.symbolCount ||
          module_.symbols[texture.payload].bindingId >= module_.bindingCount) {
        Fail(ErrorCode::InvalidCall, span);
      } else {
        module_.bindings[module_.symbols[texture.payload].bindingId].sampled = true;
      }
    }
  }

  constexpr ExpressionInfo ParseBuiltinCall(
      Token name, SourceSpan end, Builtin builtin,
      std::array<ExpressionInfo, Expression::kMaxOperands>& arguments,
      const std::array<ArenaId, Expression::kMaxOperands>& operands, uint8_t count) {
    MaterializeBuiltinArguments(arguments, count);
    Type result;
    if (!ValidateBuiltin(builtin, arguments, count, &result)) {
      Fail(ErrorCode::InvalidCall, name.span);
    }
    MarkSampledTexture(builtin, arguments[0], name.span);
    if (AllConstantSyntax(arguments, count)) {
      Fail(ErrorCode::InvalidConstantExpression, name.span);
    }
    if (builtin == Builtin::Clamp && !HasValidStaticClampBounds(arguments, count)) {
      Fail(ErrorCode::InvalidConstantExpression, name.span);
    }
    return AddExpression(
        Expression{ExpressionKind::BuiltinCall, result, SourceSpan{name.span.begin, end.end},
                   operands, count, static_cast<uint32_t>(builtin)},
        false, kInvalidArenaId, BuiltinUpperBound(builtin, arguments, count));
  }

  /// Rejects two pointer arguments of one call that address the same variable.
  ///
  /// WGSL forbids the aliasing outright, and the analyses here assume each pointee is reached
  /// through one name per call.
  /// @param arguments Materialized call arguments. @param count Argument count.
  /// @param name Callee name, used for the diagnostic span.
  constexpr void ValidateArgumentAliasing(
      const std::array<ExpressionInfo, Expression::kMaxOperands>& arguments, uint8_t count,
      Token name) {
    for (uint8_t i = 0; i < count; ++i) {
      if (ExpressionAt(arguments[i].id).type.kind != TypeKind::Pointer) {
        continue;
      }
      for (uint8_t j = i + 1; j < count; ++j) {
        if (ExpressionAt(arguments[j].id).type.kind != TypeKind::Pointer) {
          continue;
        }
        if (arguments[i].rootSymbol != kInvalidArenaId &&
            arguments[i].rootSymbol == arguments[j].rootSymbol) {
          Fail(ErrorCode::InvalidPointer, name.span);
        }
      }
    }
  }

  constexpr ExpressionInfo ParseFunctionCall(
      Token name, SourceSpan end, std::array<ExpressionInfo, Expression::kMaxOperands>& arguments,
      const std::array<ArenaId, Expression::kMaxOperands>& operands, uint8_t count) {
    for (uint16_t i = 0; i < module_.functionCount; ++i) {
      if (i >= currentFunctionId_) {
        break;
      }
      const Function& function = module_.functions[i];
      if (SameName(function.name, name)) {
        bool valid = function.stage == Stage::None && function.parameterCount == count;
        for (uint8_t j = 0; j < count && valid; ++j) {
          arguments[j] = Materialize(arguments[j], SymbolAt(function.firstParameter + j).type);
          valid = SymbolAt(function.firstParameter + j).type == ExpressionAt(arguments[j].id).type;
        }
        if (!valid) {
          Fail(ErrorCode::InvalidCall, name.span);
        }
        ValidateArgumentAliasing(arguments, count, name);
        if (currentFunctionId_ >= module_.functionCount) {
          Fail(ErrorCode::InvalidConstantExpression, name.span);
          return ErrorExpression(name.span);
        }
        module_.functions[currentFunctionId_].resourceMask |= function.resourceMask;
        return AddExpression(Expression{ExpressionKind::FunctionCall, function.returnType,
                                        SourceSpan{name.span.begin, end.end}, operands, count, i},
                             false, kInvalidArenaId, std::numeric_limits<int32_t>::max());
      }
    }
    Fail(ErrorCode::UnknownName, name.span);
    return ErrorExpression(name.span);
  }

  struct BuiltinEntry {
    std::string_view name;
    Builtin kind;
  };
  inline static constexpr BuiltinEntry kBuiltinEntries[] = {
      {"sin", Builtin::Sin},
      {"cos", Builtin::Cos},
      {"pow", Builtin::Pow},
      {"mix", Builtin::Mix},
      {"textureSample", Builtin::TextureSample},
      {"textureSampleLevel", Builtin::TextureSampleLevel},
      {"floor", Builtin::Floor},
      {"sign", Builtin::Sign},
      {"any", Builtin::Any},
      {"all", Builtin::All},
      {"abs", Builtin::Abs},
      {"clamp", Builtin::Clamp},
      {"select", Builtin::Select},
      {"min", Builtin::Min},
      {"max", Builtin::Max},
      {"ceil", Builtin::Ceil},
      {"exp", Builtin::Exp},
      {"round", Builtin::Round},
      {"sqrt", Builtin::Sqrt},
      {"dot", Builtin::Dot},
      {"length", Builtin::Length},
      {"normalize", Builtin::Normalize},
      {"saturate", Builtin::Saturate},
      {"fract", Builtin::Fract},
      {"fwidth", Builtin::Fwidth},
      {"textureLoad", Builtin::TextureLoad},
      {"textureDimensions", Builtin::TextureDimensions}};
  static constexpr auto kBuiltinName = [](const BuiltinEntry& entry) { return entry.name; };
  static_assert(NamesNonEmpty(kBuiltinEntries, kBuiltinName));
  static constexpr auto kBuiltinBuckets = BucketNames(kBuiltinEntries, kBuiltinName);

  constexpr bool BuiltinNamed(Token name, Builtin* builtin) const {
    const size_t index = FindName(name.text, kBuiltinEntries, kBuiltinBuckets, kBuiltinName);
    if (index == std::size(kBuiltinEntries)) {
      return false;
    }
    *builtin = kBuiltinEntries[index].kind;
    return true;
  }

  constexpr bool IsUnaryFloatBuiltin(Builtin builtin) const {
    constexpr Builtin kBuiltins[] = {Builtin::Abs,      Builtin::Round, Builtin::Sqrt,
                                     Builtin::Saturate, Builtin::Fract, Builtin::Fwidth,
                                     Builtin::Ceil,     Builtin::Exp,   Builtin::Floor,
                                     Builtin::Sign,     Builtin::Sin,   Builtin::Cos};
    for (Builtin candidate : kBuiltins) {
      if (candidate == builtin) {
        return true;
      }
    }
    return false;
  }

  constexpr bool IsVectorMathBuiltin(Builtin builtin) const {
    return builtin == Builtin::Dot || builtin == Builtin::Length || builtin == Builtin::Normalize;
  }

  constexpr bool ValidateVectorMathBuiltin(
      Builtin builtin, const std::array<ExpressionInfo, Expression::kMaxOperands>& arguments,
      uint8_t count, Type* result) const {
    const Type type = BuiltinArgumentType(arguments, 0);
    if (type.kind != TypeKind::F32 || type.lanes < 2 ||
        count != (builtin == Builtin::Dot ? 2 : 1)) {
      return false;
    }
    if (builtin == Builtin::Dot && type != BuiltinArgumentType(arguments, 1)) {
      return false;
    }
    *result = builtin == Builtin::Normalize ? type : Type{TypeKind::F32};
    return true;
  }

  constexpr bool ValidatePowBuiltin(
      const std::array<ExpressionInfo, Expression::kMaxOperands>& arguments, uint8_t count,
      Type* result) const {
    const Type value = BuiltinArgumentType(arguments, 0);
    if (count != 2 || value.kind != TypeKind::F32 || value != BuiltinArgumentType(arguments, 1)) {
      return false;
    }
    *result = value;
    return true;
  }

  constexpr bool ValidateMixBuiltin(
      const std::array<ExpressionInfo, Expression::kMaxOperands>& arguments, uint8_t count,
      Type* result) const {
    if (count != 3) {
      return false;
    }
    const Type value = BuiltinArgumentType(arguments, 0);
    const Type weight = BuiltinArgumentType(arguments, 2);
    if (value.kind != TypeKind::F32 || value != BuiltinArgumentType(arguments, 1) ||
        (weight != value && weight != Type{TypeKind::F32})) {
      return false;
    }
    *result = value;
    return true;
  }

  constexpr bool ValidateValueBuiltin(
      Builtin builtin, const std::array<ExpressionInfo, Expression::kMaxOperands>& arguments,
      uint8_t count, Type* result) const {
    switch (builtin) {
      case Builtin::All:
      case Builtin::Any: return ValidateAnyBuiltin(arguments, count, result);
      case Builtin::Clamp: return ValidateClampBuiltin(arguments, count, result);
      case Builtin::Select: return ValidateSelectBuiltin(arguments, count, result);
      case Builtin::Pow: return ValidatePowBuiltin(arguments, count, result);
      case Builtin::Mix: return ValidateMixBuiltin(arguments, count, result);
      case Builtin::Max:
      case Builtin::Min: return ValidateMinBuiltin(arguments, count, result);
      default: return false;
    }
  }

  constexpr bool ValidateBuiltin(
      Builtin builtin, const std::array<ExpressionInfo, Expression::kMaxOperands>& arguments,
      uint8_t count, Type* result) const {
    if (IsUnaryFloatBuiltin(builtin)) {
      return ValidateFloatBuiltin(arguments, count, result);
    }
    if (IsVectorMathBuiltin(builtin)) {
      return ValidateVectorMathBuiltin(builtin, arguments, count, result);
    }
    switch (builtin) {
      case Builtin::TextureLoad: return ValidateTextureLoadBuiltin(arguments, count, result);
      case Builtin::TextureSample:
      case Builtin::TextureSampleLevel:
        return ValidateSamplingBuiltin(builtin, arguments, count, result);
      case Builtin::TextureDimensions:
        return ValidateTextureDimensionsBuiltin(arguments, count, result);
      default: return ValidateValueBuiltin(builtin, arguments, count, result);
    }
  }

  constexpr Type BuiltinArgumentType(
      const std::array<ExpressionInfo, Expression::kMaxOperands>& arguments, uint8_t index) const {
    return ExpressionAt(arguments[index].id).type;
  }

  constexpr bool ValidateAnyBuiltin(
      const std::array<ExpressionInfo, Expression::kMaxOperands>& arguments, uint8_t count,
      Type* result) const {
    const Type value = BuiltinArgumentType(arguments, 0);
    if (count != 1 || value.kind != TypeKind::Bool || value.lanes < 2) {
      return false;
    }
    *result = Type{TypeKind::Bool};
    return true;
  }

  constexpr bool ValidateClampBuiltin(
      const std::array<ExpressionInfo, Expression::kMaxOperands>& arguments, uint8_t count,
      Type* result) const {
    const Type value = BuiltinArgumentType(arguments, 0);
    if (count != 3 || !value.isNumeric() || value != BuiltinArgumentType(arguments, 1) ||
        value != BuiltinArgumentType(arguments, 2)) {
      return false;
    }
    *result = value;
    return true;
  }

  constexpr bool ValidateSelectBuiltin(
      const std::array<ExpressionInfo, Expression::kMaxOperands>& arguments, uint8_t count,
      Type* result) const {
    const Type falseValue = BuiltinArgumentType(arguments, 0);
    const Type condition = BuiltinArgumentType(arguments, 2);
    if (count != 3 || (falseValue.kind != TypeKind::Bool && !falseValue.isNumeric()) ||
        falseValue != BuiltinArgumentType(arguments, 1) || condition.kind != TypeKind::Bool ||
        (condition.lanes != 1 && condition.lanes != falseValue.lanes)) {
      return false;
    }
    *result = falseValue;
    return true;
  }

  constexpr bool ValidateMinBuiltin(
      const std::array<ExpressionInfo, Expression::kMaxOperands>& arguments, uint8_t count,
      Type* result) const {
    const Type lhs = BuiltinArgumentType(arguments, 0);
    if (count != 2 || !lhs.isNumeric() || lhs != BuiltinArgumentType(arguments, 1)) {
      return false;
    }
    *result = lhs;
    return true;
  }

  constexpr bool ValidateFloatBuiltin(
      const std::array<ExpressionInfo, Expression::kMaxOperands>& arguments, uint8_t count,
      Type* result) const {
    const Type value = BuiltinArgumentType(arguments, 0);
    if (count != 1 || value.kind != TypeKind::F32) {
      return false;
    }
    *result = value;
    return true;
  }

  constexpr bool ValidateSamplingBuiltin(
      Builtin builtin, const std::array<ExpressionInfo, Expression::kMaxOperands>& arguments,
      uint8_t count, Type* result) const {
    const bool level = builtin == Builtin::TextureSampleLevel;
    if (count != (level ? 4 : 3) ||
        BuiltinArgumentType(arguments, 0) != Type{TypeKind::SampledTexture2d} ||
        BuiltinArgumentType(arguments, 1) != Type{TypeKind::Sampler} ||
        BuiltinArgumentType(arguments, 2) != Type{TypeKind::F32, 2} ||
        (level && BuiltinArgumentType(arguments, 3) != Type{TypeKind::F32})) {
      return false;
    }
    *result = Type{TypeKind::F32, 4};
    return true;
  }

  constexpr bool ValidateTextureLoadBuiltin(
      const std::array<ExpressionInfo, Expression::kMaxOperands>& arguments, uint8_t count,
      Type* result) const {
    if (count != 3 || BuiltinArgumentType(arguments, 0) != Type{TypeKind::SampledTexture2d} ||
        BuiltinArgumentType(arguments, 1) != Type{TypeKind::I32, 2} ||
        BuiltinArgumentType(arguments, 2) != Type{TypeKind::I32}) {
      return false;
    }
    *result = Type{TypeKind::F32, 4};
    return true;
  }

  constexpr bool ValidateTextureDimensionsBuiltin(
      const std::array<ExpressionInfo, Expression::kMaxOperands>& arguments, uint8_t count,
      Type* result) const {
    const Type texture = BuiltinArgumentType(arguments, 0);
    if (count != 1 || (texture.kind != TypeKind::SampledTexture2d &&
                       texture.kind != TypeKind::StorageTexture2d)) {
      return false;
    }
    *result = Type{TypeKind::U32, 2};
    return true;
  }

  constexpr int32_t BuiltinUpperBound(
      Builtin builtin, const std::array<ExpressionInfo, Expression::kMaxOperands>& arguments,
      uint8_t count) const {
    if (builtin == Builtin::Min && count == 2) {
      const int32_t a = arguments[0].i32UpperBound;
      const int32_t b = arguments[1].i32UpperBound;
      return a < b ? a : b;
    }
    return std::numeric_limits<int32_t>::max();
  }

  constexpr bool AllConstantSyntax(
      const std::array<ExpressionInfo, Expression::kMaxOperands>& arguments, uint8_t count) const {
    if (count == 0) {
      return false;
    }
    for (uint8_t i = 0; i < count; ++i) {
      if (!IsConstantSyntax(arguments[i].id)) {
        return false;
      }
    }
    return true;
  }

  constexpr bool HasValidStaticClampBounds(
      const std::array<ExpressionInfo, Expression::kMaxOperands>& arguments, uint8_t count) const {
    if (count != 3) {
      return true;
    }
    const bool lowStatic = IsConstantSyntax(arguments[1].id);
    const bool highStatic = IsConstantSyntax(arguments[2].id);
    if (!lowStatic || !highStatic) {
      return true;
    }
    const Type type = ExpressionAt(arguments[1].id).type;
    if (type.kind == TypeKind::I32 && type.lanes == 1) {
      int32_t low = 0;
      int32_t high = 0;
      return ConstI32Value(arguments[1].id, &low) && ConstI32Value(arguments[2].id, &high) &&
             low <= high;
    }
    if (type.kind == TypeKind::U32 && type.lanes == 1) {
      uint32_t low = 0;
      uint32_t high = 0;
      return ConstU32Value(arguments[1].id, &low) && ConstU32Value(arguments[2].id, &high) &&
             low <= high;
    }
    if (type.kind != TypeKind::F32) {
      return false;
    }
    std::array<uint32_t, 4> low = {};
    std::array<uint32_t, 4> high = {};
    uint8_t lowLanes = 0;
    uint8_t highLanes = 0;
    if (!ConstF32Components(arguments[1].id, &low, &lowLanes) ||
        !ConstF32Components(arguments[2].id, &high, &highLanes) || lowLanes != highLanes) {
      return false;
    }
    for (uint8_t i = 0; i < lowLanes; ++i) {
      if (CompareFloats(uint64_t(low[i]) << 32, uint64_t(high[i]) << 32) > 0) {
        return false;
      }
    }
    return true;
  }

  constexpr bool ConstF32Components(ArenaId expressionId, std::array<uint32_t, 4>* values,
                                    uint8_t* lanes) const {
    const Expression& expression = ExpressionAt(expressionId);
    if (expression.type.kind != TypeKind::F32) {
      return false;
    }
    if (expression.kind == ExpressionKind::Literal) {
      return ConstF32Literal(expression, values, lanes);
    }
    if (expression.kind == ExpressionKind::Unary) {
      return ConstF32Negation(expression, values, lanes);
    }
    if (expression.kind != ExpressionKind::Construct) {
      return false;
    }
    return ConstF32Construction(expression, values, lanes);
  }

  constexpr bool ConstF32Literal(const Expression& expression, std::array<uint32_t, 4>* values,
                                 uint8_t* lanes) const {
    if (expression.type.lanes != 1) {
      return false;
    }
    (*values)[0] = expression.payload;
    *lanes = 1;
    return true;
  }

  constexpr bool ConstF32Negation(const Expression& expression, std::array<uint32_t, 4>* values,
                                  uint8_t* lanes) const {
    if (static_cast<UnaryOp>(expression.payload) != UnaryOp::Negate ||
        !ConstF32Components(expression.operands[0], values, lanes)) {
      return false;
    }
    for (uint8_t i = 0; i < *lanes; ++i) {
      (*values)[i] ^= 0x80000000u;
    }
    return true;
  }

  constexpr bool ConstF32Construction(const Expression& expression, std::array<uint32_t, 4>* values,
                                      uint8_t* lanes) const {
    std::array<uint32_t, 4> assembled = {};
    uint8_t assembledLanes = 0;
    for (uint8_t argument = 0; argument < expression.operandCount; ++argument) {
      std::array<uint32_t, 4> part = {};
      uint8_t partLanes = 0;
      if (!ConstF32Components(expression.operands[argument], &part, &partLanes) ||
          assembledLanes + partLanes > expression.type.lanes) {
        return false;
      }
      for (uint8_t lane = 0; lane < partLanes; ++lane) {
        assembled[assembledLanes + lane] = part[lane];
      }
      assembledLanes += partLanes;
    }
    if (expression.operandCount == 1 && assembledLanes == 1 && expression.type.lanes > 1) {
      for (uint8_t lane = 1; lane < expression.type.lanes; ++lane) {
        assembled[lane] = assembled[0];
      }
      assembledLanes = expression.type.lanes;
    }
    if (assembledLanes != expression.type.lanes) {
      return false;
    }
    *values = assembled;
    *lanes = assembledLanes;
    return true;
  }

  constexpr uint64_t LiteralBits(const Expression& expression) const {
    return uint64_t(expression.payload) | (uint64_t(expression.literalHighBits) << 32);
  }

  constexpr ExpressionInfo NumericLiteral(Type type, uint64_t bits, SourceSpan span) {
    const int32_t bound = type == Type{TypeKind::I32} ? std::bit_cast<int32_t>(uint32_t(bits))
                                                      : std::numeric_limits<int32_t>::max();
    return AddExpression(Expression{ExpressionKind::Literal, type, span, Operands(), 0,
                                    uint32_t(bits), uint32_t(bits >> 32)},
                         false, kInvalidArenaId, bound);
  }

  constexpr Type DefaultType(Type type) const {
    if (type.kind == TypeKind::AbstractInt) {
      return Type{TypeKind::I32};
    }
    if (type.kind == TypeKind::AbstractFloat) {
      return Type{TypeKind::F32};
    }
    return type;
  }

  constexpr ExpressionInfo ParseLiteral() {
    const Token literal = token_;
    Next();
    const number::Value value = number::Parse(literal.text);
    if (value.error != number::Error::None) {
      Fail(ErrorCode::InvalidLiteral, literal.span);
      return ErrorExpression(literal.span);
    }
    const TypeKind kind = value.kind == number::Kind::AbstractInt     ? TypeKind::AbstractInt
                          : value.kind == number::Kind::AbstractFloat ? TypeKind::AbstractFloat
                          : value.kind == number::Kind::I32           ? TypeKind::I32
                          : value.kind == number::Kind::U32           ? TypeKind::U32
                                                                      : TypeKind::F32;
    return NumericLiteral(Type{kind}, value.bits, literal.span);
  }

  constexpr number::FloatResult AbstractFloatBits(const Expression& value) const {
    if (value.type.kind == TypeKind::AbstractFloat) {
      return {LiteralBits(value), true, number::Error::None};
    }
    const int64_t integer = std::bit_cast<int64_t>(LiteralBits(value));
    const bool negative = integer < 0;
    const uint64_t magnitude = negative ? uint64_t(0) - uint64_t(integer) : uint64_t(integer);
    return number::Round(number::UInt(magnitude), number::UInt(1), 0, 53, negative);
  }

  constexpr ExpressionInfo Materialize(ExpressionInfo info, Type target) {
    Expression& value = ExpressionAt(info.id);
    if (!value.type.isAbstract()) {
      return info;
    }
    if (target.isAbstract()) {
      return info;
    }
    if (value.kind != ExpressionKind::Literal || target.lanes != 1) {
      Fail(ErrorCode::TypeMismatch, value.span);
      return info;
    }
    uint64_t bits = 0;
    bool valid = true;
    if (target.kind == TypeKind::F32) {
      const auto source = AbstractFloatBits(value);
      const auto converted = number::Convert(source.bits, 53, 24);
      valid = source.error == number::Error::None && converted.error == number::Error::None;
      bits = converted.bits;
    } else if (value.type.kind == TypeKind::AbstractInt &&
               (target.kind == TypeKind::I32 || target.kind == TypeKind::U32)) {
      const int64_t integer = std::bit_cast<int64_t>(LiteralBits(value));
      valid = target.kind == TypeKind::I32 ? integer >= INT32_MIN && integer <= INT32_MAX
                                           : integer >= 0 && uint64_t(integer) <= UINT32_MAX;
      bits = uint32_t(integer);
      if (valid && target.kind == TypeKind::I32) {
        info.i32UpperBound = int32_t(integer);
      }
    } else {
      valid = false;
    }
    if (!valid) {
      Fail(ErrorCode::InvalidConstantExpression, value.span);
      return info;
    }
    value.type = target;
    value.payload = uint32_t(bits);
    value.literalHighBits = 0;
    return info;
  }

  constexpr ExpressionInfo NegateAbstract(Token op, ExpressionInfo value) {
    const Expression& input = ExpressionAt(value.id);
    uint64_t bits = LiteralBits(input);
    if (op.kind != TokenKind::Minus) {
      Fail(ErrorCode::TypeMismatch, op.span);
      return value;
    }
    if (input.type.kind == TypeKind::AbstractInt) {
      if (bits == (uint64_t(1) << 63)) {
        Fail(ErrorCode::InvalidConstantExpression, op.span);
      }
      bits = uint64_t(0) - bits;
    } else {
      bits ^= uint64_t(1) << 63;
    }
    return NumericLiteral(input.type, bits, {op.span.begin, input.span.end});
  }

  constexpr void MaterializeBuiltinArguments(
      std::array<ExpressionInfo, Expression::kMaxOperands>& arguments, uint8_t count) {
    Type target;
    for (uint8_t i = 0; i < count; ++i) {
      const Type type = ExpressionAt(arguments[i].id).type;
      if (type.isNumeric()) {
        target = Type{type.kind};
        break;
      }
      if (type.kind == TypeKind::AbstractFloat) {
        target = Type{TypeKind::F32};
      }
    }
    if (target.kind == TypeKind::Void) {
      target = Type{TypeKind::I32};
    }
    for (uint8_t i = 0; i < count; ++i) {
      arguments[i] = Materialize(arguments[i], target);
    }
  }

  constexpr int CompareFloats(uint64_t left, uint64_t right) const {
    const uint64_t sign = uint64_t(1) << 63;
    if ((left & ~sign) == 0 && (right & ~sign) == 0) {
      return 0;
    }
    if ((left & sign) != (right & sign)) {
      return left & sign ? -1 : 1;
    }
    const int order = left < right ? -1 : left > right ? 1 : 0;
    return left & sign ? -order : order;
  }

  constexpr ExpressionInfo AbstractComparison(Token op, int order, SourceSpan span) {
    bool value = false;
    switch (op.kind) {
      case TokenKind::Less: value = order < 0; break;
      case TokenKind::LessEqual: value = order <= 0; break;
      case TokenKind::Greater: value = order > 0; break;
      case TokenKind::GreaterEqual: value = order >= 0; break;
      case TokenKind::Equal: value = order == 0; break;
      case TokenKind::NotEqual: value = order != 0; break;
      default: Fail(ErrorCode::TypeMismatch, op.span); break;
    }
    return NumericLiteral(Type{TypeKind::Bool}, value, span);
  }

  constexpr ExpressionInfo FoldAbstractIntegers(Token op, const Expression& left,
                                                const Expression& right, SourceSpan span) {
    const int64_t a = std::bit_cast<int64_t>(LiteralBits(left)),
                  b = std::bit_cast<int64_t>(LiteralBits(right));
    int64_t value = 0;
    bool valid = true;
    switch (op.kind) {
      case TokenKind::BitAnd: value = std::bit_cast<int64_t>(uint64_t(a) & uint64_t(b)); break;
      case TokenKind::Plus:
        valid = !(b > 0 && a > INT64_MAX - b) && !(b < 0 && a < INT64_MIN - b);
        if (valid) {
          value = a + b;
        }
        break;
      case TokenKind::Minus:
        valid = !(b < 0 && a > INT64_MAX + b) && !(b > 0 && a < INT64_MIN + b);
        if (valid) {
          value = a - b;
        }
        break;
      case TokenKind::Star: {
        const bool negative = (a < 0) != (b < 0);
        const uint64_t ma = a < 0 ? uint64_t(0) - uint64_t(a) : uint64_t(a);
        const uint64_t mb = b < 0 ? uint64_t(0) - uint64_t(b) : uint64_t(b);
        const auto product = number::UInt(ma).multiply(number::UInt(mb));
        valid = product.valid && product.used <= 2 &&
                product.small() <= uint64_t(INT64_MAX) + uint64_t(negative);
        if (valid) {
          value =
              std::bit_cast<int64_t>(negative ? uint64_t(0) - product.small() : product.small());
        }
        break;
      }
      case TokenKind::Slash:
      case TokenKind::Percent:
        valid = b != 0 && !(a == INT64_MIN && b == -1);
        if (valid) {
          value = op.kind == TokenKind::Slash ? a / b : a % b;
        }
        break;
      default: return AbstractComparison(op, a < b ? -1 : a > b ? 1 : 0, span);
    }
    if (!valid) {
      Fail(ErrorCode::InvalidConstantExpression, op.span);
    }
    return NumericLiteral(Type{TypeKind::AbstractInt}, uint64_t(value), span);
  }

  constexpr ExpressionInfo ResolveAbstractBinary(Token op, ExpressionInfo lhs, ExpressionInfo rhs) {
    const Expression& left = ExpressionAt(lhs.id);
    const Expression& right = ExpressionAt(rhs.id);
    if (!left.type.isAbstract() || !right.type.isAbstract()) {
      Type target = left.type.isAbstract() ? right.type : left.type;
      target = target.kind == TypeKind::Matrix ? Type{TypeKind::F32} : Type{target.kind};
      lhs = Materialize(lhs, target);
      rhs = Materialize(rhs, target);
      if (failed()) {
        return ErrorExpression(op.span);
      }
      return MakeBinary(op, lhs, rhs);
    }
    const SourceSpan span{SyntaxOf(lhs).begin, SyntaxOf(rhs).end};
    if (left.type.kind == TypeKind::AbstractInt && right.type.kind == TypeKind::AbstractInt) {
      return FoldAbstractIntegers(op, left, right, span);
    }
    const auto a = AbstractFloatBits(left), b = AbstractFloatBits(right);
    if (a.error != number::Error::None || b.error != number::Error::None) {
      Fail(ErrorCode::InvalidConstantExpression, op.span);
    }
    number::Op operation;
    switch (op.kind) {
      case TokenKind::Plus: operation = number::Op::Add; break;
      case TokenKind::Minus: operation = number::Op::Subtract; break;
      case TokenKind::Star: operation = number::Op::Multiply; break;
      case TokenKind::Slash: operation = number::Op::Divide; break;
      default: return AbstractComparison(op, CompareFloats(a.bits, b.bits), span);
    }
    const auto value = number::Evaluate(operation, a.bits, b.bits, 53);
    if (value.error != number::Error::None) {
      Fail(ErrorCode::InvalidConstantExpression, op.span);
    }
    const ExpressionInfo folded = NumericLiteral(Type{TypeKind::AbstractFloat}, value.bits, span);
    RecordFoldedConstant(span, folded.id);
    return folded;
  }

  constexpr bool IsValidI32ConstantOperation(BinaryOp op, ArenaId lhs, ArenaId rhs) const {
    int32_t left = 0;
    int32_t right = 0;
    if (!ConstI32Value(lhs, &left) || !ConstI32Value(rhs, &right)) {
      return false;
    }
    switch (op) {
      case BinaryOp::BitAnd: return true;
      case BinaryOp::Add:
        return static_cast<int64_t>(left) + right <= std::numeric_limits<int32_t>::max() &&
               static_cast<int64_t>(left) + right >= std::numeric_limits<int32_t>::min();
      case BinaryOp::Sub:
        return static_cast<int64_t>(left) - right <= std::numeric_limits<int32_t>::max() &&
               static_cast<int64_t>(left) - right >= std::numeric_limits<int32_t>::min();
      case BinaryOp::Mul:
        return static_cast<int64_t>(left) * right <= std::numeric_limits<int32_t>::max() &&
               static_cast<int64_t>(left) * right >= std::numeric_limits<int32_t>::min();
      case BinaryOp::Div:
      case BinaryOp::Mod:
        return right != 0 && (left != std::numeric_limits<int32_t>::min() || right != -1);
      default: return false;
    }
  }

  constexpr bool IsValidU32ConstantOperation(BinaryOp op, ArenaId lhs, ArenaId rhs) const {
    uint32_t left = 0;
    uint32_t right = 0;
    if (!ConstU32Value(lhs, &left) || !ConstU32Value(rhs, &right)) {
      return false;
    }
    switch (op) {
      case BinaryOp::BitAnd: return true;
      case BinaryOp::Add: return left <= std::numeric_limits<uint32_t>::max() - right;
      case BinaryOp::Sub: return left >= right;
      case BinaryOp::Mul: return right == 0 || left <= std::numeric_limits<uint32_t>::max() / right;
      case BinaryOp::Div:
      case BinaryOp::Mod: return right != 0;
      default: return false;
    }
  }

  /**
   * Folds constant f32 arithmetic as WGSL evaluates it at shader creation. Each lane is the
   * correctly rounded f32 result, ties to even, and a scalar operand applies to every lane. A lane
   * that overflows, divides by zero or is NaN fails, as does an operand other than a literal, its
   * negation or a vector construction of those.
   * @param op Operator token, used for the diagnostic span. @param binary Add, Sub, Mul or Div.
   * @param lhs Left constant operand. @param rhs Right constant operand.
   * @param result Validated f32 scalar or vector result type.
   */
  constexpr ExpressionInfo FoldF32Arithmetic(Token op, BinaryOp binary, ExpressionInfo lhs,
                                             ExpressionInfo rhs, Type result) {
    const SourceSpan span{SyntaxOf(lhs).begin, SyntaxOf(rhs).end};
    std::array<uint32_t, 4> left = {};
    std::array<uint32_t, 4> right = {};
    uint8_t leftLanes = 0;
    uint8_t rightLanes = 0;
    if (!ConstF32Components(lhs.id, &left, &leftLanes) ||
        !ConstF32Components(rhs.id, &right, &rightLanes)) {
      Fail(ErrorCode::InvalidConstantExpression, op.span);
      return ErrorExpression(span);
    }
    std::array<uint32_t, 4> lanes = {};
    for (uint8_t lane = 0; lane < result.lanes; ++lane) {
      const number::FloatResult value =
          number::Evaluate(F32Operation(binary), left[leftLanes == 1 ? 0 : lane],
                           right[rightLanes == 1 ? 0 : lane], 24);
      if (value.error != number::Error::None) {
        Fail(ErrorCode::InvalidConstantExpression, op.span);
        return ErrorExpression(span);
      }
      lanes[lane] = uint32_t(value.bits);
    }
    const ExpressionInfo folded = F32Constant(result, lanes, span);
    RecordFoldedConstant(span, folded.id);
    return folded;
  }

  /// Records an outermost folded f32 or abstract-float expression for the WGSL projection. The
  /// folds nested in it were recorded last, so they are dropped from the end. Its source must not
  /// overlap another fold and must hold balanced brackets, so that replacing it keeps the
  /// projection's structure.
  /// @param span Complete source of the folded expression. @param expression Folded value.
  constexpr void RecordFoldedConstant(SourceSpan span, ArenaId expression) {
    uint16_t& count = module_.foldedConstantCount;
    bool overlaps = false;
    while (count > 0 && module_.foldedConstants[count - 1].span.begin >= span.begin) {
      overlaps = overlaps || module_.foldedConstants[count - 1].span.end > span.end;
      --count;
    }
    overlaps = overlaps || (count > 0 && module_.foldedConstants[count - 1].span.end > span.begin);
    if (overlaps || !BalancedSource(span)) {
      Fail(ErrorCode::UnsupportedConstruct, span);
      return;
    }
    if (count == ModuleLimits::kMaxFoldedConstants) {
      Fail(ErrorCode::ExpressionLimit, span);
      return;
    }
    module_.foldedConstants[count++] = FoldedConstant{span, expression};
  }

  /// Records the abstract-float negation p result of p operand as the outermost fold when the
  /// operand holds the last recorded fold, as in `-(1.0 / 3.0)`. The projection then carries the
  /// negated value, in f32 once the parser converts it, rather than an abstract value a browser
  /// would negate and then round either way. Other operations on a fold need no record: f32
  /// negation is exact, and conversions and constructions convert the folded node in place.
  /// @param op Unary operator. @param operand Negated expression. @param result Negation.
  constexpr void RecordNegatedFold(Token op, const ExpressionInfo& operand,
                                   const ExpressionInfo& result) {
    const uint16_t count = module_.foldedConstantCount;
    const SourceSpan source = SyntaxOf(operand);
    if (op.kind == TokenKind::Minus &&
        ExpressionAt(result.id).type.kind == TypeKind::AbstractFloat && count > 0 &&
        module_.foldedConstants[count - 1].span.begin >= source.begin) {
      RecordFoldedConstant(SourceSpan{op.span.begin, source.end}, result.id);
    }
  }

  /// Returns whether the parentheses and brackets in p span balance, ignoring `//` comments.
  constexpr bool BalancedSource(SourceSpan span) const {
    int32_t depth = 0;
    uint32_t position = span.begin;
    while (position < span.end && depth >= 0) {
      if (sourceData_[position] == '/' && position + 1 < span.end &&
          sourceData_[position + 1] == '/') {
        while (position < span.end && sourceData_[position] != '\n') {
          ++position;
        }
        continue;
      }
      depth += BracketDepthChange(sourceData_[position]);
      ++position;
    }
    return depth == 0;
  }

  /// Returns +1 for an opening parenthesis or bracket, -1 for a closing one, and 0 otherwise.
  static constexpr int32_t BracketDepthChange(char character) {
    if (character == '(' || character == '[') {
      return 1;
    }
    return character == ')' || character == ']' ? -1 : 0;
  }

  /// Returns the soft-float operation for an f32 arithmetic operator.
  /// @param binary Add, Sub, Mul or Div.
  static constexpr number::Op F32Operation(BinaryOp binary) {
    switch (binary) {
      case BinaryOp::Add: return number::Op::Add;
      case BinaryOp::Sub: return number::Op::Subtract;
      case BinaryOp::Mul: return number::Op::Multiply;
      default: return number::Op::Divide;
    }
  }

  /// Returns an f32 literal, or a vector construction of literals, holding folded lane bits.
  /// @param type F32 scalar or vector type. @param lanes Lane bits. @param span Folded source.
  constexpr ExpressionInfo F32Constant(Type type, const std::array<uint32_t, 4>& lanes,
                                       SourceSpan span) {
    if (type.lanes == 1) {
      return NumericLiteral(Type{TypeKind::F32}, lanes[0], span);
    }
    std::array<ArenaId, Expression::kMaxOperands> operands = Operands();
    for (uint8_t lane = 0; lane < type.lanes; ++lane) {
      operands[lane] = NumericLiteral(Type{TypeKind::F32}, lanes[lane], span).id;
    }
    return AddExpression(Expression{ExpressionKind::Construct, type, span, operands, type.lanes},
                         false, kInvalidArenaId, std::numeric_limits<int32_t>::max());
  }

  constexpr Type MatrixProductType(Type left, Type right) const {
    if (left.kind == TypeKind::Matrix && right.kind == TypeKind::Matrix) {
      if (left.columns != right.rows) {
        return {};
      }
      Type result = left;
      result.columns = right.columns;
      return result;
    }
    if (left.kind == TypeKind::Matrix && right.kind == TypeKind::F32) {
      if (right.lanes == 1) {
        return left;
      }
      return right.lanes == left.columns ? Type{TypeKind::F32, left.rows} : Type{};
    }
    if (right.kind == TypeKind::Matrix && left.kind == TypeKind::F32) {
      if (left.lanes == 1) {
        return right;
      }
      return left.lanes == right.rows ? Type{TypeKind::F32, right.columns} : Type{};
    }
    return {};
  }

  constexpr ExpressionInfo MakeMatrixProduct(Token op, ExpressionInfo lhs, ExpressionInfo rhs) {
    const Type result = MatrixProductType(ExpressionAt(lhs.id).type, ExpressionAt(rhs.id).type);
    if (op.kind != TokenKind::Star || result.kind == TypeKind::Void) {
      Fail(ErrorCode::TypeMismatch, op.span);
    }
    if (IsConstantSyntax(lhs.id) && IsConstantSyntax(rhs.id)) {
      Fail(ErrorCode::InvalidConstantExpression, op.span);
    }
    return AddExpression(
        Expression{ExpressionKind::Binary,
                   result,
                   {ExpressionAt(lhs.id).span.begin, ExpressionAt(rhs.id).span.end},
                   Operands(lhs.id, rhs.id),
                   2,
                   uint32_t(BinaryOp::Mul)},
        false, kInvalidArenaId, std::numeric_limits<int32_t>::max());
  }

  /// Lane values of a constant i32 or u32 scalar or vector.
  struct IntegerLanes {
    std::array<uint32_t, 4> bits = {};  //!< Lane bits; signed lanes are two's complement.
    uint8_t count = 0;                  //!< Number of valid lanes.
  };

  /**
   * Shifts the bits of a constant i32 or u32 under WGSL's creation-time rules.
   *
   * @param left True for `<<`. @param isSigned True for i32, whose right shift is arithmetic.
   * @param value Bits of the shifted value. @param amount Shift amount.
   * @param result Receives the shifted bits.
   * @return False for an amount at or above 32, or for a left shift that discards a bit differing
   *   from the result's sign bit (i32) or a set bit (u32).
   */
  static constexpr bool ShiftBits(bool left, bool isSigned, uint32_t value, uint32_t amount,
                                  uint32_t* result) {
    if (amount >= 32) {
      return false;
    }
    if (!left) {
      *result = isSigned ? std::bit_cast<uint32_t>(std::bit_cast<int32_t>(value) >> amount)
                         : value >> amount;
      return true;
    }
    // An i32 keeps its amount + 1 most significant bits equal; a u32 discards only zero bits.
    const uint32_t checked = isSigned ? amount + 1 : amount;
    if (checked != 0) {
      const uint32_t top = value >> (32 - checked);
      const uint32_t ones = checked == 32 ? 0xffffffffu : (1u << checked) - 1u;
      if (top != 0 && (!isSigned || top != ones)) {
        return false;
      }
    }
    *result = value << amount;
    return true;
  }

  /// Evaluates a constant i32 or u32 scalar to its bits.
  /// @param id Expression to evaluate. @param bits Receives two's-complement bits.
  constexpr bool ConstIntegerBits(ArenaId id, uint32_t* bits) const {
    int32_t signedValue = 0;
    if (ConstI32Value(id, &signedValue)) {
      *bits = std::bit_cast<uint32_t>(signedValue);
      return true;
    }
    return ConstU32Value(id, bits);
  }

  /// Evaluates every lane of a constant i32 or u32 scalar or vector. Vector lanes come from a zero
  /// value or a constructor of same-kind constant components, including a scalar splat.
  /// @param id Expression to evaluate. @param lanes Receives the lane bits.
  constexpr bool ConstIntegerLanes(ArenaId id, IntegerLanes* lanes) const {
    const Expression& expression = ExpressionAt(id);
    if (expression.type.kind != TypeKind::I32 && expression.type.kind != TypeKind::U32) {
      return false;
    }
    if (expression.type.lanes == 1) {
      lanes->count = 1;
      return ConstIntegerBits(id, &lanes->bits[0]);
    }
    if (expression.kind == ExpressionKind::Zero) {
      *lanes = IntegerLanes{{}, expression.type.lanes};
      return true;
    }
    return expression.kind == ExpressionKind::Construct &&
           ConstIntegerConstruction(expression, lanes);
  }

  /// Evaluates a vector constructor of same-kind constant i32 or u32 components.
  /// @param expression Vector Construct node. @param lanes Receives the lane bits.
  constexpr bool ConstIntegerConstruction(const Expression& expression, IntegerLanes* lanes) const {
    IntegerLanes assembled;
    for (uint8_t operand = 0; operand < expression.operandCount; ++operand) {
      IntegerLanes part;
      if (ExpressionAt(expression.operands[operand]).type.kind != expression.type.kind ||
          !ConstIntegerLanes(expression.operands[operand], &part) ||
          assembled.count + part.count > expression.type.lanes) {
        return false;
      }
      for (uint8_t lane = 0; lane < part.count; ++lane) {
        assembled.bits[assembled.count + lane] = part.bits[lane];
      }
      assembled.count += part.count;
    }
    if (expression.operandCount == 1 && assembled.count == 1) {
      assembled.bits.fill(assembled.bits[0]);
      assembled.count = expression.type.lanes;
    }
    if (assembled.count != expression.type.lanes) {
      return false;
    }
    *lanes = assembled;
    return true;
  }

  /// Applies WGSL's creation-time shift rules: a constant amount is below 32 in every lane, and a
  /// left shift of a constant value by a constant amount does not overflow. Constant syntax this
  /// profile cannot evaluate is rejected rather than assumed to be in range.
  /// @param op Operator token. @param lhs Shifted i32 or u32 value. @param rhs u32 amount.
  constexpr void ValidateShiftConstants(Token op, ExpressionInfo lhs, ExpressionInfo rhs) {
    if (!IsConstantSyntax(rhs.id)) {
      return;
    }
    IntegerLanes amounts;
    bool amountsValid = ConstIntegerLanes(rhs.id, &amounts);
    for (uint8_t lane = 0; amountsValid && lane < amounts.count; ++lane) {
      amountsValid = amounts.bits[lane] < 32;
    }
    if (!amountsValid) {
      Fail(ErrorCode::InvalidConstantExpression, ExpressionAt(rhs.id).span);
      return;
    }
    if (op.kind != TokenKind::ShiftLeft || !IsConstantSyntax(lhs.id)) {
      return;
    }
    const bool isSigned = ExpressionAt(lhs.id).type.kind == TypeKind::I32;
    IntegerLanes values;
    bool valid = ConstIntegerLanes(lhs.id, &values) && values.count == amounts.count;
    for (uint8_t lane = 0; valid && lane < values.count; ++lane) {
      uint32_t shifted = 0;
      valid = ShiftBits(true, isSigned, values.bits[lane], amounts.bits[lane], &shifted);
    }
    if (!valid) {
      Fail(ErrorCode::InvalidConstantExpression, op.span);
    }
  }

  /// Folds a shift of an abstract integer by a constant amount over the 64-bit abstract range. A
  /// left shift may discard only copies of the result's sign bit, and an amount must be below 64.
  /// @param op Operator token. @param lhs Abstract integer literal. @param rhs Constant u32 amount.
  constexpr ExpressionInfo FoldAbstractShift(Token op, ExpressionInfo lhs, ExpressionInfo rhs) {
    const Expression& left = ExpressionAt(lhs.id);
    const Expression& right = ExpressionAt(rhs.id);
    const SourceSpan span{left.span.begin, right.span.end};
    const Type abstractInt{TypeKind::AbstractInt};
    uint32_t amount = 0;
    if (left.kind != ExpressionKind::Literal || !ConstU32Value(rhs.id, &amount) || amount >= 64) {
      Fail(ErrorCode::InvalidConstantExpression, right.span);
      return NumericLiteral(abstractInt, 0, span);
    }
    const int64_t value = std::bit_cast<int64_t>(LiteralBits(left));
    if (op.kind == TokenKind::ShiftRight) {
      return NumericLiteral(abstractInt, std::bit_cast<uint64_t>(value >> amount), span);
    }
    const int64_t top = value >> (63 - amount);
    if (top != 0 && top != -1) {
      Fail(ErrorCode::InvalidConstantExpression, op.span);
    }
    return NumericLiteral(abstractInt, std::bit_cast<uint64_t>(value) << amount, span);
  }

  /**
   * Returns `value << amount` or `value >> amount` under WGSL's shift overloads: the value is an
   * i32 or u32 scalar or vector, and the amount is u32, or vecN<u32> for an N-lane value.
   *
   * An abstract amount materializes to u32. An abstract value folds to an abstract integer
   * against a constant amount and concretizes to i32 against a runtime amount.
   * @param op Operator token. @param lhs Shifted value. @param rhs Shift amount.
   */
  constexpr ExpressionInfo MakeShift(Token op, ExpressionInfo lhs, ExpressionInfo rhs) {
    const SourceSpan span{ExpressionAt(lhs.id).span.begin, ExpressionAt(rhs.id).span.end};
    if (ExpressionAt(lhs.id).type.kind == TypeKind::AbstractFloat ||
        ExpressionAt(rhs.id).type.kind == TypeKind::AbstractFloat) {
      Fail(ErrorCode::TypeMismatch, op.span);
      return ErrorExpression(span);
    }
    rhs = Materialize(rhs, Type{TypeKind::U32});
    if (ExpressionAt(lhs.id).type.kind == TypeKind::AbstractInt &&
        ExpressionAt(rhs.id).type == Type{TypeKind::U32}) {
      if (IsConstantSyntax(rhs.id)) {
        return FoldAbstractShift(op, lhs, rhs);
      }
      lhs = Materialize(lhs, Type{TypeKind::I32});
    }
    if (failed()) {
      return ErrorExpression(span);
    }
    const Type value = ExpressionAt(lhs.id).type;
    if ((value.kind != TypeKind::I32 && value.kind != TypeKind::U32) ||
        ExpressionAt(rhs.id).type != Type{TypeKind::U32, value.lanes}) {
      Fail(ErrorCode::TypeMismatch, op.span);
      return ErrorExpression(span);
    }
    ValidateShiftConstants(op, lhs, rhs);
    const BinaryOp shift =
        op.kind == TokenKind::ShiftLeft ? BinaryOp::ShiftLeft : BinaryOp::ShiftRight;
    return AddExpression(Expression{ExpressionKind::Binary, value, span, Operands(lhs.id, rhs.id),
                                    2, static_cast<uint32_t>(shift)},
                         false, kInvalidArenaId, std::numeric_limits<int32_t>::max());
  }

  enum class BinaryGroup : uint8_t {
    None,
    Arithmetic,
    Relational,
    And,
    Or,
    BitAnd,
    Shift,
  };

  constexpr BinaryGroup GroupOf(TokenKind kind) const {
    if (kind == TokenKind::BitAnd) {
      return BinaryGroup::BitAnd;
    }
    if (IsShiftToken(kind)) {
      return BinaryGroup::Shift;
    }
    if (kind == TokenKind::And) {
      return BinaryGroup::And;
    }
    if (kind == TokenKind::Or) {
      return BinaryGroup::Or;
    }
    if (kind == TokenKind::Equal || kind == TokenKind::NotEqual || kind == TokenKind::Less ||
        kind == TokenKind::LessEqual || kind == TokenKind::Greater ||
        kind == TokenKind::GreaterEqual) {
      return BinaryGroup::Relational;
    }
    return BinaryGroup::Arithmetic;
  }

  /// Returns whether an ungrouped shift may be an operand of p parent. Both operands of a shift are
  /// unary expressions, so a shift never takes an ungrouped operator; only a comparison or a
  /// short-circuit operator takes an ungrouped shift.
  /// @param parent Group of the enclosing operator.
  static constexpr bool TakesUngroupedShift(BinaryGroup parent) {
    return parent == BinaryGroup::Relational || parent == BinaryGroup::And ||
           parent == BinaryGroup::Or;
  }

  constexpr bool GroupsCompatible(BinaryGroup parent, BinaryGroup child) const {
    if (child == BinaryGroup::None) {
      return true;
    }
    if (parent == BinaryGroup::BitAnd || child == BinaryGroup::BitAnd) {
      return parent == child;
    }
    if (parent == BinaryGroup::Shift || child == BinaryGroup::Shift) {
      return TakesUngroupedShift(parent);
    }
    if (parent == BinaryGroup::Relational && child == BinaryGroup::Relational) {
      return false;
    }
    return !((parent == BinaryGroup::And && child == BinaryGroup::Or) ||
             (parent == BinaryGroup::Or && child == BinaryGroup::And));
  }

  constexpr ExpressionInfo MakeBinary(Token op, ExpressionInfo lhs, ExpressionInfo rhs) {
    const BinaryGroup group = GroupOf(op.kind);
    if (!GroupsCompatible(group, static_cast<BinaryGroup>(lhs.ungroupedBinary)) ||
        !GroupsCompatible(group, static_cast<BinaryGroup>(rhs.ungroupedBinary))) {
      Fail(ErrorCode::UnsupportedConstruct, op.span);
    }
    ExpressionInfo result =
        IsShiftToken(op.kind) ? MakeShift(op, lhs, rhs) : MakeBinaryImpl(op, lhs, rhs);
    result.ungroupedBinary = static_cast<uint8_t>(group);
    return result;
  }

  constexpr ExpressionInfo MakeBinaryImpl(Token op, ExpressionInfo lhs, ExpressionInfo rhs) {
    if (ExpressionAt(lhs.id).type.isAbstract() || ExpressionAt(rhs.id).type.isAbstract()) {
      return ResolveAbstractBinary(op, lhs, rhs);
    }
    const Type left = ExpressionAt(lhs.id).type;
    const Type right = ExpressionAt(rhs.id).type;
    if (left.kind == TypeKind::Matrix || right.kind == TypeKind::Matrix) {
      return MakeMatrixProduct(op, lhs, rhs);
    }
    BinaryOp binary;
    Type result;
    bool valid = true;
    switch (op.kind) {
      case TokenKind::BitAnd: binary = BinaryOp::BitAnd; break;
      case TokenKind::Plus: binary = BinaryOp::Add; break;
      case TokenKind::Minus: binary = BinaryOp::Sub; break;
      case TokenKind::Star: binary = BinaryOp::Mul; break;
      case TokenKind::Slash: binary = BinaryOp::Div; break;
      case TokenKind::Percent: binary = BinaryOp::Mod; break;
      case TokenKind::Less: binary = BinaryOp::Lt; break;
      case TokenKind::LessEqual: binary = BinaryOp::Le; break;
      case TokenKind::Greater: binary = BinaryOp::Gt; break;
      case TokenKind::GreaterEqual: binary = BinaryOp::Ge; break;
      case TokenKind::Equal: binary = BinaryOp::Eq; break;
      case TokenKind::NotEqual: binary = BinaryOp::Ne; break;
      case TokenKind::And: binary = BinaryOp::And; break;
      case TokenKind::Or: binary = BinaryOp::Or; break;
      default:
        binary = BinaryOp::Add;
        valid = false;
        break;
    }
    if (binary == BinaryOp::BitAnd) {
      valid = left == right && (left.kind == TypeKind::I32 || left.kind == TypeKind::U32);
      result = left;
    } else if (binary == BinaryOp::And || binary == BinaryOp::Or) {
      valid = valid && left == Type{TypeKind::Bool} && right == Type{TypeKind::Bool};
      result = Type{TypeKind::Bool};
    } else if (binary == BinaryOp::Lt || binary == BinaryOp::Le || binary == BinaryOp::Gt ||
               binary == BinaryOp::Ge) {
      valid = valid && left.isNumeric() && left == right;
      result = Type{TypeKind::Bool, left.lanes};
    } else if (binary == BinaryOp::Eq || binary == BinaryOp::Ne) {
      valid = valid && left == right && left.lanes == 1 &&
              (left.kind == TypeKind::Bool || left.isNumeric());
      result = Type{TypeKind::Bool};
    } else if (binary == BinaryOp::Mul || binary == BinaryOp::Div || binary == BinaryOp::Add ||
               binary == BinaryOp::Sub) {
      valid = valid && left.isNumeric() && right.isNumeric() && left.kind == right.kind;
      if (left.lanes == right.lanes) {
        result = left;
      } else if (left.lanes > 1 && right.lanes == 1) {
        result = left;
      } else if (right.lanes > 1 && left.lanes == 1) {
        result = right;
      } else {
        valid = false;
      }
    } else {
      valid = valid && left.isNumeric() && left == right;
      if (binary == BinaryOp::Mod) {
        valid = valid && left.kind != TypeKind::F32 && left.lanes == 1;
      }
      result = left;
    }
    if (!valid) {
      Fail(ErrorCode::TypeMismatch, op.span);
    }
    if (valid && (binary == BinaryOp::Div || binary == BinaryOp::Mod)) {
      int32_t rhsI32 = 0;
      uint32_t rhsU32 = 0;
      if ((ConstI32Value(rhs.id, &rhsI32) && rhsI32 == 0) ||
          (ConstU32Value(rhs.id, &rhsU32) && rhsU32 == 0)) {
        Fail(ErrorCode::InvalidConstantExpression, op.span);
      } else if ((right.kind == TypeKind::I32 && IsConstantSyntax(rhs.id) &&
                  !ConstI32Value(rhs.id, &rhsI32)) ||
                 (right.kind == TypeKind::U32 && IsConstantSyntax(rhs.id) &&
                  !ConstU32Value(rhs.id, &rhsU32))) {
        Fail(ErrorCode::InvalidConstantExpression, op.span);
      }
      int32_t lhsI32 = 0;
      if (binary == BinaryOp::Div && ConstI32Value(lhs.id, &lhsI32) &&
          lhsI32 == std::numeric_limits<int32_t>::min() && rhsI32 == -1) {
        Fail(ErrorCode::InvalidConstantExpression, op.span);
      }
    }
    if (valid && IsConstantSyntax(lhs.id) && IsConstantSyntax(rhs.id)) {
      if (result.kind == TypeKind::F32) {
        return FoldF32Arithmetic(op, binary, lhs, rhs, result);
      }
      int32_t constantI32 = 0;
      uint32_t constantU32 = 0;
      if ((result == Type{TypeKind::I32} && !ConstI32Value(lhs.id, &constantI32)) ||
          (result == Type{TypeKind::U32} && !ConstU32Value(lhs.id, &constantU32))) {
        Fail(ErrorCode::InvalidConstantExpression, op.span);
      }
      if (result == Type{TypeKind::I32} && !ConstI32Value(rhs.id, &constantI32)) {
        Fail(ErrorCode::InvalidConstantExpression, op.span);
      }
      if (result == Type{TypeKind::U32} && !ConstU32Value(rhs.id, &constantU32)) {
        Fail(ErrorCode::InvalidConstantExpression, op.span);
      }
      if (result == Type{TypeKind::I32} && !IsValidI32ConstantOperation(binary, lhs.id, rhs.id)) {
        Fail(ErrorCode::InvalidConstantExpression, op.span);
      }
      if (result == Type{TypeKind::U32} && !IsValidU32ConstantOperation(binary, lhs.id, rhs.id)) {
        Fail(ErrorCode::InvalidConstantExpression, op.span);
      }
    }
    int32_t bound = std::numeric_limits<int32_t>::max();
    if (result == Type{TypeKind::I32} && binary == BinaryOp::Add &&
        lhs.i32UpperBound != std::numeric_limits<int32_t>::max() &&
        rhs.i32UpperBound != std::numeric_limits<int32_t>::max()) {
      const int64_t sum = int64_t(lhs.i32UpperBound) + rhs.i32UpperBound;
      if (sum >= INT32_MIN && sum <= INT32_MAX) {
        bound = int32_t(sum);
      }
    }
    return AddExpression(
        Expression{ExpressionKind::Binary, result,
                   SourceSpan{ExpressionAt(lhs.id).span.begin, ExpressionAt(rhs.id).span.end},
                   Operands(lhs.id, rhs.id), 2, static_cast<uint32_t>(binary)},
        false, kInvalidArenaId, bound);
  }

  constexpr ExpressionInfo AddExpression(Expression expression, bool mutableLvalue, ArenaId root,
                                         int32_t upperBound) {
    if (module_.expressionCount == ModuleLimits::kMaxExpressions) {
      Fail(ErrorCode::ExpressionLimit, expression.span);
      return {};
    }
    uint16_t depth = 1;
    for (uint8_t i = 0; i < expression.operandCount; ++i) {
      const ArenaId operand = expression.operands[i];
      if (operand < module_.expressionCount && expressionTreeDepths_[operand] >= depth) {
        depth = expressionTreeDepths_[operand] + 1;
      }
    }
    if (depth > ModuleLimits::kMaxNesting) {
      Fail(ErrorCode::NestingLimit, expression.span);
      return {};
    }
    const ArenaId id = module_.expressionCount++;
    expressionTreeDepths_[id] = depth;
    module_.expressions[id] = expression;
    expressionRoots_[id] = root;
    expressionUpperBounds_[id] = upperBound;
    return ExpressionInfo{id, mutableLvalue, root, upperBound};
  }

  constexpr ExpressionInfo ErrorExpression(SourceSpan span) {
    return AddExpression(Expression{ExpressionKind::Literal, Type{}, span, Operands(), 0, 0}, false,
                         kInvalidArenaId, std::numeric_limits<int32_t>::max());
  }

  constexpr bool ConstI32Value(ArenaId expressionId, int32_t* value) const {
    if (expressionId == kInvalidArenaId) {
      return false;
    }
    const Expression& expression = ExpressionAt(expressionId);
    if (expression.type != Type{TypeKind::I32}) {
      return false;
    }
    if (expression.kind == ExpressionKind::Literal) {
      *value = static_cast<int32_t>(expression.payload);
      return true;
    }
    if (expression.kind == ExpressionKind::Unary &&
        static_cast<UnaryOp>(expression.payload) == UnaryOp::Negate) {
      int32_t operand = 0;
      if (!ConstI32Value(expression.operands[0], &operand) ||
          operand == std::numeric_limits<int32_t>::min()) {
        return false;
      }
      *value = -operand;
      return true;
    }
    if (expression.kind == ExpressionKind::Convert) {
      return ConstI32Value(expression.operands[0], value);
    }
    if (expression.kind == ExpressionKind::Binary) {
      return EvaluateI32Operation(expression, value);
    }
    return false;
  }

  constexpr bool ConstU32Value(ArenaId expressionId, uint32_t* value) const {
    if (expressionId == kInvalidArenaId) {
      return false;
    }
    const Expression& expression = ExpressionAt(expressionId);
    if (expression.type != Type{TypeKind::U32}) {
      return false;
    }
    if (expression.kind == ExpressionKind::Literal) {
      *value = expression.payload;
      return true;
    }
    if (expression.kind == ExpressionKind::Convert) {
      return ConstU32Value(expression.operands[0], value);
    }
    if (expression.kind == ExpressionKind::Binary) {
      return EvaluateU32Operation(expression, value);
    }
    return false;
  }

  /// Evaluates a constant scalar shift, failing as \ref ShiftBits does.
  /// @param expression Shift node with an i32 or u32 value and a u32 amount.
  /// @param bits Receives the result bits.
  constexpr bool EvaluateShift(const Expression& expression, uint32_t* bits) const {
    uint32_t amount = 0;
    uint32_t value = 0;
    return ConstU32Value(expression.operands[1], &amount) &&
           ConstIntegerBits(expression.operands[0], &value) &&
           ShiftBits(static_cast<BinaryOp>(expression.payload) == BinaryOp::ShiftLeft,
                     expression.type.kind == TypeKind::I32, value, amount, bits);
  }

  /// Returns whether p op is `<<` or `>>`, whose amount operand is always u32.
  static constexpr bool IsShift(BinaryOp op) {
    return op == BinaryOp::ShiftLeft || op == BinaryOp::ShiftRight;
  }

  /// Evaluates a constant i32 binary node, including a shift of an i32 by a u32 amount.
  /// @param expression Binary node of type i32. @param value Receives the result.
  constexpr bool EvaluateI32Operation(const Expression& expression, int32_t* value) const {
    if (!IsShift(static_cast<BinaryOp>(expression.payload))) {
      return EvaluateI32Binary(expression, value);
    }
    uint32_t bits = 0;
    if (!EvaluateShift(expression, &bits)) {
      return false;
    }
    *value = std::bit_cast<int32_t>(bits);
    return true;
  }

  /// Evaluates a constant u32 binary node, including a shift.
  /// @param expression Binary node of type u32. @param value Receives the result.
  constexpr bool EvaluateU32Operation(const Expression& expression, uint32_t* value) const {
    return IsShift(static_cast<BinaryOp>(expression.payload))
               ? EvaluateShift(expression, value)
               : EvaluateU32Binary(expression, value);
  }

  constexpr bool EvaluateI32Binary(const Expression& expression, int32_t* value) const {
    int32_t left = 0;
    int32_t right = 0;
    if (!ConstI32Value(expression.operands[0], &left) ||
        !ConstI32Value(expression.operands[1], &right)) {
      return false;
    }
    const BinaryOp op = static_cast<BinaryOp>(expression.payload);
    int64_t result = 0;
    if (op == BinaryOp::Add) {
      result = static_cast<int64_t>(left) + right;
    } else if (op == BinaryOp::Sub) {
      result = static_cast<int64_t>(left) - right;
    } else if (op == BinaryOp::Mul) {
      result = static_cast<int64_t>(left) * right;
    } else if (op == BinaryOp::Div || op == BinaryOp::Mod) {
      if (right == 0 || (left == std::numeric_limits<int32_t>::min() && right == -1)) {
        return false;
      }
      result = op == BinaryOp::Div ? left / right : left % right;
    } else {
      return false;
    }
    if (result < std::numeric_limits<int32_t>::min() ||
        result > std::numeric_limits<int32_t>::max()) {
      return false;
    }
    *value = static_cast<int32_t>(result);
    return true;
  }

  constexpr bool EvaluateU32Binary(const Expression& expression, uint32_t* value) const {
    uint32_t left = 0;
    uint32_t right = 0;
    if (!ConstU32Value(expression.operands[0], &left) ||
        !ConstU32Value(expression.operands[1], &right)) {
      return false;
    }
    switch (static_cast<BinaryOp>(expression.payload)) {
      case BinaryOp::Add:
        if (left > std::numeric_limits<uint32_t>::max() - right) {
          return false;
        }
        *value = left + right;
        return true;
      case BinaryOp::Sub:
        if (left < right) {
          return false;
        }
        *value = left - right;
        return true;
      case BinaryOp::Mul:
        if (right != 0 && left > std::numeric_limits<uint32_t>::max() / right) {
          return false;
        }
        *value = left * right;
        return true;
      case BinaryOp::Div:
        if (right == 0) {
          return false;
        }
        *value = left / right;
        return true;
      case BinaryOp::Mod:
        if (right == 0) {
          return false;
        }
        *value = left % right;
        return true;
      default: return false;
    }
  }

  constexpr bool IsConstantProjection(ExpressionKind kind) const {
    return kind == ExpressionKind::Unary || kind == ExpressionKind::Convert ||
           kind == ExpressionKind::Swizzle || kind == ExpressionKind::Member;
  }

  constexpr bool IsConstantSyntax(ArenaId expressionId) const {
    if (expressionId == kInvalidArenaId) {
      return false;
    }
    const Expression& expression = ExpressionAt(expressionId);
    if (expression.kind == ExpressionKind::Literal || expression.kind == ExpressionKind::Zero) {
      return true;
    }
    if (IsConstantProjection(expression.kind)) {
      return IsConstantSyntax(expression.operands[0]);
    }
    if (expression.kind == ExpressionKind::Binary || expression.kind == ExpressionKind::Index) {
      return IsConstantSyntax(expression.operands[0]) && IsConstantSyntax(expression.operands[1]);
    }
    if (expression.kind == ExpressionKind::Construct) {
      for (uint8_t i = 0; i < expression.operandCount; ++i) {
        if (!IsConstantSyntax(expression.operands[i])) {
          return false;
        }
      }
      return true;
    }
    return false;
  }

  constexpr ArenaId AddStatement(Statement statement) {
    if (module_.statementCount == ModuleLimits::kMaxStatements) {
      Fail(ErrorCode::StatementLimit, statement.span);
      return kInvalidArenaId;
    }
    const ArenaId id = module_.statementCount++;
    module_.statements[id] = statement;
    return id;
  }

  const std::string_view source_;
  // Keep repeated lexer accesses independent of standard-library constexpr checks.
  const char* const sourceData_;
  const size_t sourceSize_;
  Module module_;
  Diagnostic diagnostic_;
  Expression invalidExpression_;
  Statement invalidStatement_;
  Symbol invalidSymbol_;
  Token token_;
  TemplateDiscovery discovery_;
  uint32_t cursor_ = 0;
  uint16_t tokenCount_ = 0;
  std::array<ArenaId, ModuleLimits::kMaxSymbols> activeSymbols_ = {};
  /// Module constants, the only symbols \ref ModuleNameInUse compares by name.
  std::array<ArenaId, ModuleLimits::kMaxSymbols> constantSymbols_ = {};
  uint16_t constantCount_ = 0;
  std::array<uint16_t, ModuleLimits::kMaxNesting> scopeStarts_ = {};
  std::array<int32_t, ModuleLimits::kMaxSymbols> symbolUpperBounds_ = {};
  std::array<ArenaId, ModuleLimits::kMaxExpressions> expressionRoots_ = {};
  std::array<uint16_t, ModuleLimits::kMaxExpressions> expressionTreeDepths_ = {};
  std::array<int32_t, ModuleLimits::kMaxExpressions> expressionUpperBounds_ = {};
  uint16_t activeCount_ = 0;
  uint16_t scopeDepth_ = 0;
  uint16_t expressionDepth_ = 0;
  uint16_t unaryDepth_ = 0;
  Type currentFunctionReturnType_;
  ArenaId currentFunctionId_ = kInvalidArenaId;
  uint16_t loopDepth_ = 0;
  uint16_t switchDepth_ = 0;
  std::array<uint16_t, ModuleLimits::kMaxNesting> switchLoopDepth_{};
  std::array<bool, ModuleLimits::kMaxNesting> switchBreakSeen_{};
  std::array<bool, ModuleLimits::kMaxLoopDepth> loopBreakSeen_{};
  uint16_t conditionalDepth_ = 0;
};

}  // namespace detail

/**
 * Parses and validates WGSL in the supported frontend profile.
 *
 * The profile accepts flat numeric buffer structures, group-zero resources, helper functions before
 * their callers, compute/vertex/fragment entries, scalar/vector/matrix expressions, structured
 * conditionals and positive-increment for loops, and the builtins represented by Builtin.
 * Break/continue require a loop; discard and derivatives require a fragment entry. Derivatives are
 * restricted to straight-line entry code before any conditional/loop and outside short-circuit RHS.
 * Helpers are pure numeric functions over read-only globals and by-value parameters.
 * Numeric literals include bounded decimal/hexadecimal forms, abstract scalars and scalar module
 * constants. Abstract scalar arithmetic and constant f32 scalar/vector `+`, `-`, `*` and `/` over
 * literals, their negations and vector constructions of them are evaluated at shader creation, and
 * a result that is not finite fails. Constant f32 arithmetic over other operands, constant matrix
 * arithmetic, constant builtin calls and cross-scalar constant conversions remain unsupported.
 * Static f32 clamp bounds support literals, unary negation and vector construction, with low <=
 * high required in every lane. Floor and sign accept runtime f32 scalars/vectors in this profile.
 * Other unsupported constructs fail explicitly.
 *
 * @param source ASCII WGSL bytes to parse.
 * @return A fully validated fixed-arena module or a diagnostic with its offending byte range.
 */
constexpr ParseResult Parse(std::string_view source) {
  return detail::Parser(source).parse();
}

}  // namespace donner::gpu::shader::wgsl
