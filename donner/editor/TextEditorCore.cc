#include "donner/editor/TextEditorCore.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>

#include "donner/base/StringUtils.h"
#include "donner/base/Utf8.h"
#include "donner/base/Utils.h"
#include "donner/editor/CssSourceSyntax.h"

namespace donner::editor {

namespace {

constexpr bool IsAscii(char c) {
  return static_cast<unsigned char>(c) <= 127;
}

/// Check if a character is a UTF-8 continuation byte.
bool isUtfSequence(char c) {
  return (c & 0xC0) == 0x80;
}

/// Index of the first byte of the glyph that ends at \p lastIndex in \p line: the lead byte of the
/// UTF-8 sequence holding it, or \p lastIndex itself when no preceding lead claims it (a stray
/// continuation byte is a glyph of its own, as TextBuffer::glyphByteLength walks it forward).
int GlyphStartBefore(const Line& line, int lastIndex) {
  const int minStart = std::max(0, lastIndex - 3);
  int start = lastIndex;
  while (start > minStart && isUtfSequence(line[start].character)) {
    --start;
  }
  return start + TextBuffer::glyphByteLength(line, start) > lastIndex ? start : lastIndex;
}

/// Encode a UTF-32 character to UTF-8 in the given buffer. Mirrors ImGui's
/// `ImTextCharToUtf8` so the core can avoid depending on `imgui.h` while
/// preserving exact byte output for `handleRegularCharacter`.
int textCharToUtf8(char* buf, char32_t c) {
  if (c < 0x80) {
    buf[0] = static_cast<char>(c);
    buf[1] = '\0';
    return 1;
  }
  if (c < 0x800) {
    buf[0] = static_cast<char>(0xC0 | (c >> 6));
    buf[1] = static_cast<char>(0x80 | (c & 0x3F));
    buf[2] = '\0';
    return 2;
  }
  if (c < 0x10000) {
    buf[0] = static_cast<char>(0xE0 | (c >> 12));
    buf[1] = static_cast<char>(0x80 | ((c >> 6) & 0x3F));
    buf[2] = static_cast<char>(0x80 | (c & 0x3F));
    buf[3] = '\0';
    return 3;
  }
  if (c < 0x110000) {
    buf[0] = static_cast<char>(0xF0 | (c >> 18));
    buf[1] = static_cast<char>(0x80 | ((c >> 12) & 0x3F));
    buf[2] = static_cast<char>(0x80 | ((c >> 6) & 0x3F));
    buf[3] = static_cast<char>(0x80 | (c & 0x3F));
    buf[4] = '\0';
    return 4;
  }
  // Invalid - write replacement character.
  buf[0] = '?';
  buf[1] = '\0';
  return 1;
}

bool matchesCommentStart(std::string_view line, size_t index, std::string_view commentStart) {
  if (commentStart.empty()) {
    return false;
  }
  if (index + commentStart.size() > line.size()) {
    return false;
  }
  return std::equal(commentStart.begin(), commentStart.end(), line.begin() + index);
}

bool matchesCommentEnd(std::string_view line, size_t index, std::string_view commentEnd) {
  if (commentEnd.empty()) {
    return false;
  }
  if (index + 1 < commentEnd.size()) {
    return false;
  }
  return std::equal(commentEnd.begin(), commentEnd.end(),
                    line.begin() + index + 1 - commentEnd.size());
}

enum class SourceEditBoundaryBias {
  Before,
  After,
};

std::size_t MapExternalSourceEditOffset(std::size_t point, std::size_t editStart,
                                        std::size_t removedLength, std::size_t insertedLength,
                                        SourceEditBoundaryBias bias) {
  const std::size_t editEnd = editStart + removedLength;
  if (point < editStart) {
    return point;
  }

  if (removedLength == 0 && point == editStart) {
    return bias == SourceEditBoundaryBias::After ? editStart + insertedLength : editStart;
  }

  if (point > editEnd) {
    if (insertedLength >= removedLength) {
      return point + (insertedLength - removedLength);
    }
    return point - (removedLength - insertedLength);
  }

  if (point == editStart && bias == SourceEditBoundaryBias::Before) {
    return editStart;
  }
  return editStart + insertedLength;
}

SourceEditBoundaryBias SelectionEndpointBias(std::size_t point, std::size_t selectionStart,
                                             std::size_t selectionEnd) {
  if (selectionStart == selectionEnd) {
    return SourceEditBoundaryBias::Before;
  }

  return point == std::max(selectionStart, selectionEnd) ? SourceEditBoundaryBias::After
                                                         : SourceEditBoundaryBias::Before;
}

}  // namespace

// ---------------------------------------------------------------------------
// Construction
// ---------------------------------------------------------------------------

TextEditorCore::TextEditorCore() = default;
TextEditorCore::~TextEditorCore() = default;

// ---------------------------------------------------------------------------
// Language definition + palette
// ---------------------------------------------------------------------------

void TextEditorCore::setLanguageDefinition(const LanguageDefinition& langDef) {
  languageDefinition_ = langDef;
  colorize();
}

void TextEditorCore::setSvgLanguageDefinition() {
  setLanguageDefinition(LanguageDefinition::SVG());
}

// ---------------------------------------------------------------------------
// Basic accessors
// ---------------------------------------------------------------------------

std::string TextEditorCore::getText() const {
  return text_.getText();
}

std::string TextEditorCore::getText(const Coordinates& start, const Coordinates& end) const {
  return text_.getText(start, end);
}

std::string TextEditorCore::getSelectedText() const {
  return getText(state_.selectionStart, state_.selectionEnd);
}

std::vector<SourceEditIntent> TextEditorCore::takePendingSourceEditIntents() {
  std::vector<SourceEditIntent> result;
  result.swap(pendingSourceEditIntents_);
  return result;
}

void TextEditorCore::appendSourceEditIntent(SourceEditIntent intent) {
  if (intent.removedLength == 0 && intent.replacement.empty()) {
    return;
  }

  if (!pendingSourceEditIntents_.empty()) {
    const SourceEditIntent& previous = pendingSourceEditIntents_.back();
    if (previous.offset == intent.offset && previous.removedLength == intent.removedLength &&
        previous.replacement == intent.replacement && previous.kind == intent.kind) {
      return;
    }
  }

  intent.bufferVersion = ++sourceEditIntentVersion_;
  pendingSourceEditIntents_.push_back(std::move(intent));
  if (sourceEditIntentHook) {
    sourceEditIntentHook(pendingSourceEditIntents_.back());
  }
}

void TextEditorCore::recordSourceEditIntent(const UndoRecord& record, SourceEditIntentKind kind) {
  std::string_view removed = record.removed;
  std::string_view replacement = record.added;
  Coordinates start = !record.removed.empty() ? record.removedStart : record.addedStart;
  Coordinates removedEnd = !record.removed.empty() ? record.removedEnd : start;
  Coordinates replacementEnd = !record.added.empty() ? record.addedEnd : start;

  if (kind == SourceEditIntentKind::Undo) {
    removed = record.added;
    replacement = record.removed;
    start = !record.added.empty() ? record.addedStart : record.removedStart;
    removedEnd = !record.added.empty() ? record.addedEnd : start;
    replacementEnd = !record.removed.empty() ? record.removedEnd : start;
  }

  SourceEditIntentKind classifiedKind = kind;
  if (classifiedKind == SourceEditIntentKind::Unknown) {
    if (removed.empty()) {
      classifiedKind = SourceEditIntentKind::Insert;
    } else if (replacement.empty()) {
      classifiedKind = SourceEditIntentKind::Delete;
    } else {
      classifiedKind = SourceEditIntentKind::Replace;
    }
  }

  appendSourceEditIntent(SourceEditIntent{
      .offset = text_.getByteOffset(start),
      .removedLength = removed.size(),
      .replacement = std::string(replacement),
      .kind = classifiedKind,
      .start = SourceEditPoint{.line = start.line, .column = start.column},
      .removedEnd = SourceEditPoint{.line = removedEnd.line, .column = removedEnd.column},
      .replacementEnd =
          SourceEditPoint{.line = replacementEnd.line, .column = replacementEnd.column},
  });
}

Coordinates TextEditorCore::getActualCursorCoordinates() const {
  return sanitizeCoordinates(state_.cursorPosition);
}

Coordinates TextEditorCore::sanitizeCoordinates(const Coordinates& value) const {
  // A position before the first line clamps to the buffer start, mirroring how a position past
  // the last line clamps to the buffer end; keeping its column would order it after (0, 0).
  if (value.line < 0) {
    return Coordinates(0, 0);
  }

  int line = value.line;
  int column = value.column;

  // Handle out of bounds line numbers
  if (line >= text_.getTotalLines()) {
    line = text_.getTotalLines() - 1;
    column = text_.getLineMaxColumn(line);
    return Coordinates(line, column);
  }

  // Clamp column to valid range
  column = std::max(0, std::min(column, text_.getLineMaxColumn(line)));

  return Coordinates(line, column);
}

void TextEditorCore::advance(Coordinates& coords) const {
  if (coords.line >= text_.getTotalLines()) {
    return;
  }

  const Line& line = text_.getLineGlyphs(coords.line);
  const auto charIndex = text_.getCharacterIndex(coords);

  if (charIndex + 1 < static_cast<int>(line.size())) {
    // Get length of current UTF-8 sequence at position
    int delta = TextBuffer::glyphByteLength(line, charIndex);
    const int newIndex = std::min(charIndex + delta, static_cast<int>(line.size()) - 1);
    coords.column = text_.getCharacterColumn(coords.line, newIndex);
  } else {
    // Move to start of next line
    ++coords.line;
    coords.column = 0;
  }
}

unsigned int TextEditorCore::getGlyphColor(const Glyph& glyph) const {
  if (!colorizerEnabled_) {
    return palette_[static_cast<int>(ColorIndex::Default)];
  }

  if (glyph.isComment) {
    return palette_[static_cast<int>(ColorIndex::Comment)];
  }

  if (glyph.isMultiLineComment) {
    return palette_[static_cast<int>(ColorIndex::MultiLineComment)];
  }

  return palette_[static_cast<int>(glyph.colorIndex)];
}

// ---------------------------------------------------------------------------
// Buffer mutation wrappers (update fold / error / changed-line bookkeeping
// owned by the core).
// ---------------------------------------------------------------------------

void TextEditorCore::deleteRange(const Coordinates& start, const Coordinates& end) {
  text_.deleteRange(start, end);

  // Update scrollbar markers if enabled
  if (scrollbarMarkers_) {
    for (int i = 0; i < changedLines_.size(); i++) {
      if (changedLines_[i] > end.line) {
        changedLines_[i] -= (end.line - start.line);
      } else if (changedLines_[i] > start.line && changedLines_[i] < end.line) {
        changedLines_.erase(changedLines_.begin() + i);
        i--;
      }
    }
  }

  textChanged_ = true;
  fireContentUpdate();
}

int TextEditorCore::insertTextAt(Coordinates& /* inout */ where, std::string_view text,
                                 bool indent) {
  // Insert the text using TextBuffer, which handles basic insertion
  const int totalLines = text_.insertTextAt(where, text, indent);

  // Handle fold markers which TextBuffer doesn't manage
  for (size_t i = 0; i < text.length(); ++i) {
    if (text[i] == '{') {
      foldBegin_.push_back(where);
      foldSorted_ = false;
    } else if (text[i] == '}') {
      foldEnd_.push_back(where);
      foldSorted_ = false;
    }
  }

  // Track changes for scrollbar markers
  if (scrollbarMarkers_) {
    if (std::find(changedLines_.begin(), changedLines_.end(), where.line) == changedLines_.end()) {
      changedLines_.push_back(where.line);
    }
  }

  // Set flags and trigger callback
  textChanged_ = true;
  fireContentUpdate();

  return totalLines;
}

void TextEditorCore::removeLine(int start, int end) {
  UTILS_RELEASE_ASSERT(end >= start);
  UTILS_RELEASE_ASSERT(text_.getTotalLines() > static_cast<size_t>(end - start));
  const int removedLineCount = end - start + 1;

  // Update error markers
  ErrorMarkers updatedMarkers;
  for (const auto& marker : errorMarkers_) {
    if (marker.first >= start && marker.first <= end) {
      continue;
    }
    const int line = marker.first > end ? marker.first - removedLineCount : marker.first;
    updatedMarkers.insert({line, marker.second});
  }
  errorMarkers_ = std::move(updatedMarkers);

  // Remove lines from buffer
  text_.removeLine(start, end + 1);

  // Update scrollbar markers
  if (scrollbarMarkers_) {
    for (int i = 0; i < static_cast<int>(changedLines_.size()); i++) {
      if (changedLines_[i] > end) {
        changedLines_[i] -= removedLineCount;
      } else if (changedLines_[i] >= start && changedLines_[i] <= end) {
        changedLines_.erase(changedLines_.begin() + i);
        i--;
      }
    }
  }

  textChanged_ = true;
  fireContentUpdate();
}

void TextEditorCore::removeLine(int index) {
  UTILS_RELEASE_ASSERT(text_.getTotalLines() > 1);

  // Update error markers
  ErrorMarkers updatedMarkers;
  for (const auto& marker : errorMarkers_) {
    int line = marker.first > index ? marker.first - 1 : marker.first;
    if (line - 1 == index) {
      continue;
    }
    updatedMarkers.insert({line, marker.second});
  }
  errorMarkers_ = std::move(updatedMarkers);

  // Remove line from buffer
  text_.removeLine(index);

  // Remove folds
  removeFolds(Coordinates(index, 0), Coordinates(index, 100000));

  // Update scrollbar markers
  if (scrollbarMarkers_) {
    for (int i = 0; i < static_cast<int>(changedLines_.size()); i++) {
      if (changedLines_[i] > index) {
        changedLines_[i]--;
      } else if (changedLines_[i] == index) {
        changedLines_.erase(changedLines_.begin() + i);
        i--;
      }
    }
  }

  textChanged_ = true;
  fireContentUpdate();
}

Line& TextEditorCore::insertLine(int index, int column) {
  Line& result = text_.insertLine(index, column);

  // Update fold positions
  for (auto& fold : foldBegin_) {
    if (fold.line > index - 1 || (fold.line == index - 1 && fold.column >= column)) {
      fold.line++;
    }
  }

  for (auto& fold : foldEnd_) {
    if (fold.line > index - 1 || (fold.line == index - 1 && fold.column >= column)) {
      fold.line++;
    }
  }

  // Update error markers
  ErrorMarkers updatedMarkers;
  for (const auto& marker : errorMarkers_) {
    updatedMarkers.insert({marker.first >= index ? marker.first + 1 : marker.first, marker.second});
  }
  errorMarkers_ = std::move(updatedMarkers);

  return result;
}

namespace {

// Local helper mirroring TextEditor::updateFoldColumn. It takes an
// explicit reference to the matching foldEnd marker because the original
// derived one from pointer arithmetic (`&fold - &foldBegin_[0]`) which
// implicitly assumed `folds` was `foldBegin_`. Making the dependency
// explicit avoids the undefined pointer arithmetic without changing the
// computed result.
void updateFoldColumnImpl(Coordinates& fold, const Coordinates& matchingEnd,
                          const Coordinates& start, const Coordinates& end, const TextBuffer& text,
                          int tabSize) {
  if (start.line >= text.getTotalLines()) {
    return;
  }

  const Line& startLine = text.getLineGlyphs(start.line);
  int colOffset = 0;
  int charIndex = 0;
  bool skipped = false;
  const int bracketEndCharIndex = text.getCharacterIndex(matchingEnd);

  while (charIndex < static_cast<int>(startLine.size()) &&
         (!skipped || (skipped && charIndex < bracketEndCharIndex))) {
    char c = startLine[charIndex].character;
    charIndex += TextBuffer::glyphByteLength(startLine, charIndex);

    if (c == '\t') {
      colOffset = (colOffset / tabSize) * tabSize + tabSize;
    } else {
      colOffset++;
    }

    if (charIndex == static_cast<int>(startLine.size()) && end.line < text.getTotalLines() &&
        !skipped) {
      charIndex = text.getCharacterIndex(end);
      skipped = true;
    }
  }

  fold.column = colOffset;
}

}  // namespace

void TextEditorCore::removeFolds(const Coordinates& start, const Coordinates& end) {
  removeFolds(foldBegin_, start, end);
  removeFolds(foldEnd_, start, end);
}

void TextEditorCore::removeFolds(std::vector<Coordinates>& folds, const Coordinates& start,
                                 const Coordinates& end) {
  const bool deleteFullyLastLine = end.line >= text_.getTotalLines() || end.column >= 100000;

  for (int i = 0; i < static_cast<int>(folds.size()); i++) {
    if (folds[i].line < start.line || folds[i].line > end.line) {
      if (folds[i].line > end.line) {
        folds[i].line -= (end.line - start.line) + deleteFullyLastLine;
      }
      continue;
    }

    // Handle fold on start line
    if (folds[i].line == start.line && start.line != end.line) {
      if (folds[i].column >= start.column) {
        folds.erase(folds.begin() + i);
        foldSorted_ = false;
        i--;
      }
      continue;
    }

    // Handle fold on end line
    if (folds[i].line == end.line) {
      if (folds[i].column < end.column) {
        if (end.line != start.line || folds[i].column >= start.column) {
          folds.erase(folds.begin() + i);
          foldSorted_ = false;
          i--;
        }
      } else {
        if (end.line == start.line) {
          folds[i].column = std::max(0, folds[i].column - (end.column - start.column));
        } else {
          // The original used `foldEnd_[&fold - &foldBegin_[0]]` to pick
          // the matching end marker - preserve that semantic when the
          // folds vector is `foldBegin_` and fall back to the current
          // fold itself otherwise.
          const Coordinates& matchingEnd =
              (&folds == &foldBegin_ && i < static_cast<int>(foldEnd_.size())) ? foldEnd_[i]
                                                                               : folds[i];
          updateFoldColumnImpl(folds[i], matchingEnd, start, end, text_, tabSize_);
          folds[i].line -= (end.line - start.line);
        }
      }
      continue;
    }

    // Handle folds in between
    folds.erase(folds.begin() + i);
    foldSorted_ = false;
    i--;
  }
}

// ---------------------------------------------------------------------------
// Undo / redo
// ---------------------------------------------------------------------------

void TextEditorCore::addUndo(UndoRecord& record) {
  undoBuffer_.resize(static_cast<size_t>(undoIndex_ + 1));
  undoBuffer_.back() = record;
  ++undoIndex_;
}

bool TextEditorCore::canUndo() const {
  return undoIndex_ > 0;
}

bool TextEditorCore::canRedo() const {
  return undoIndex_ < static_cast<int>(undoBuffer_.size());
}

void TextEditorCore::undo(int steps) {
  while (canUndo() && steps-- > 0) {
    UndoRecord& record = undoBuffer_[--undoIndex_];
    record.undo(this);
    recordSourceEditIntent(record, SourceEditIntentKind::Undo);
    textChanged_ = true;
    fireContentUpdate();
  }
}

void TextEditorCore::redo(int steps) {
  while (canRedo() && steps-- > 0) {
    UndoRecord& record = undoBuffer_[undoIndex_++];
    record.redo(this);
    recordSourceEditIntent(record, SourceEditIntentKind::Redo);
    textChanged_ = true;
    fireContentUpdate();
  }
}

// ---------------------------------------------------------------------------
// Word boundaries
// ---------------------------------------------------------------------------

namespace {

/// Word-boundary classification used by `findWordStart` / `findWordEnd`.
/// Characters in the same class belong to the same "word run" - so a
/// click on a letter selects the contiguous letters/digits, a click
/// on a punctuation character selects the contiguous punctuation
/// run, and a click on a space selects the contiguous whitespace
/// run. This is the standard double-click behavior in most editors
/// and is independent of syntax highlighting (which the previous
/// implementation relied on, with the result that text without a
/// language definition was treated as one giant word).
enum class WordClass : std::uint8_t {
  Alphanum,
  Whitespace,
  Punctuation,
};

struct CodepointRange {
  char32_t first;
  char32_t last;
};

bool InCodepointRanges(char32_t cp, std::span<const CodepointRange> ranges) {
  return std::any_of(ranges.begin(), ranges.end(), [cp](const CodepointRange& range) {
    return cp >= range.first && cp <= range.last;
  });
}

/// Decodes a validated UTF-8 code point at \p glyphStart in \p line, or returns std::nullopt for
/// malformed byte sequences (stray continuation bytes, 0xF8-0xFF, truncated sequences).
std::optional<char32_t> DecodeValidGlyphCodepoint(const Line& line, int glyphStart) {
  const int len = TextBuffer::glyphByteLength(line, glyphStart);
  std::array<char, 4> bytes{};
  for (int i = 0; i < len && i < 4; ++i) {
    bytes[i] = line[glyphStart + i].character;
  }
  const std::string_view view(bytes.data(), static_cast<std::size_t>(len));
  const auto [cp, consumed] = Utf8::NextCodepoint(view);
  if (consumed != len) {
    return std::nullopt;
  }
  if (cp == Utf8::kUnicodeReplacementCharacter && view != "\xEF\xBF\xBD") {
    return std::nullopt;
  }
  return cp;
}

WordClass ClassifyCodepoint(char32_t cp) {
  static constexpr CodepointRange kUnicodeSpaceRanges[] = {
      {0x00A0, 0x00A0},  // NO-BREAK SPACE
      {0x1680, 0x1680},  // OGHAM SPACE MARK
      {0x2000, 0x200A},  // EN QUAD..HAIR SPACE
      {0x202F, 0x202F},  // NARROW NO-BREAK SPACE
      {0x205F, 0x205F},  // MEDIUM MATHEMATICAL SPACE
      {0x3000, 0x3000},  // IDEOGRAPHIC SPACE
  };
  static constexpr CodepointRange kUnicodePunctuationRanges[] = {
      {0x2013, 0x2014},  // EN DASH, EM DASH
      {0x2018, 0x2019},  // SINGLE QUOTATION MARKS
      {0x201C, 0x201D},  // DOUBLE QUOTATION MARKS
      {0xFF01, 0xFF0F},  // FULLWIDTH EXCLAMATION..SOLIDUS
      {0xFF1A, 0xFF20},  // FULLWIDTH COLON..COMMERCIAL AT
      {0xFF3B, 0xFF40},  // FULLWIDTH LEFT SQUARE BRACKET..GRAVE ACCENT
      {0xFF5B, 0xFF65},  // FULLWIDTH LEFT CURLY BRACKET..HALFWIDTH MIDDLE DOT
  };
  if (cp < 0x80) {
    const char ascii = static_cast<char>(cp);
    if (StringUtils::IsAsciiWhitespace(ascii)) {
      return WordClass::Whitespace;
    }
    if (StringUtils::IsAsciiAlnum(ascii) || ascii == '_') {
      return WordClass::Alphanum;
    }
    return WordClass::Punctuation;
  }
  if (InCodepointRanges(cp, kUnicodeSpaceRanges)) {
    return WordClass::Whitespace;
  }
  if (InCodepointRanges(cp, kUnicodePunctuationRanges)) {
    return WordClass::Punctuation;
  }
  return WordClass::Alphanum;
}

WordClass ClassifyGlyph(const Line& line, int glyphStart) {
  const std::optional<char32_t> cp = DecodeValidGlyphCodepoint(line, glyphStart);
  // Malformed bytes stay word characters so they advance without splitting as separators.
  return cp ? ClassifyCodepoint(*cp) : WordClass::Alphanum;
}

/// True for a typed character that requests autocomplete: an ASCII letter or underscore.
/// @param character Typed code point.
bool IsAutocompleteTriggerCharacter(char32_t character) {
  if (character > 127) {
    return false;
  }
  const char lowered = StringUtils::ToLowerAscii(static_cast<char>(character));
  return (lowered >= 'a' && lowered <= 'z') || character == '_';
}

/// True for glyphs that start a word for \ref TextEditorCore::findNextWord: ASCII letters and
/// digits, and non-separator multi-byte glyphs.
bool IsNextWordGlyph(const Line& line, int glyphStart) {
  return ClassifyGlyph(line, glyphStart) == WordClass::Alphanum &&
         line[glyphStart].character != '_';
}

/// True for glyphs that keyboard word movement treats as part of a word: ASCII letters, digits,
/// underscore, and non-separator multi-byte glyphs.
bool IsWordMovementGlyph(const Line& line, int glyphStart) {
  return ClassifyGlyph(line, glyphStart) == WordClass::Alphanum;
}

}  // namespace

Coordinates TextEditorCore::findWordStart(const Coordinates& from) const {
  if (from.line >= text_.getTotalLines()) {
    return from;
  }

  const Line& line = text_.getLineGlyphs(from.line);
  const int charIndex = text_.getCharacterIndex(from);

  if (charIndex >= static_cast<int>(line.size())) {
    return from;
  }

  // Walk backwards while the previous glyph is in the same class as the start glyph.
  const WordClass startClass = ClassifyGlyph(line, charIndex);
  int currentIndex = charIndex;
  while (currentIndex > 0) {
    const int prevStart = GlyphStartBefore(line, currentIndex - 1);
    if (ClassifyGlyph(line, prevStart) != startClass) {
      break;
    }
    currentIndex = prevStart;
  }

  return Coordinates(from.line, text_.getCharacterColumn(from.line, currentIndex));
}

Coordinates TextEditorCore::findWordEnd(const Coordinates& from) const {
  if (from.line >= text_.getTotalLines()) {
    return from;
  }

  const Line& line = text_.getLineGlyphs(from.line);
  const int charIndex = text_.getCharacterIndex(from);

  if (charIndex >= static_cast<int>(line.size())) {
    return from;
  }

  // Walk forward while subsequent glyphs are in the same class as the start glyph.
  const WordClass startClass = ClassifyGlyph(line, charIndex);
  int currentIndex = charIndex;
  while (currentIndex < static_cast<int>(line.size())) {
    if (ClassifyGlyph(line, currentIndex) != startClass) {
      break;
    }
    currentIndex += TextBuffer::glyphByteLength(line, currentIndex);
  }

  return Coordinates(from.line, text_.getCharacterColumn(from.line, currentIndex));
}

Coordinates TextEditorCore::findNextWord(const Coordinates& from) const {
  if (from.line >= text_.getTotalLines()) {
    return from;
  }

  Coordinates current = from;
  int charIndex = text_.getCharacterIndex(from);
  bool isWord = false;
  bool skip = false;

  // Check initial glyph
  if (current.line < text_.getTotalLines()) {
    const Line& line = text_.getLineGlyphs(current.line);
    if (charIndex < static_cast<int>(line.size())) {
      isWord = IsNextWordGlyph(line, charIndex);
      skip = isWord;
    }
  }

  // Find next word start
  while (!isWord || skip) {
    if (current.line >= text_.getTotalLines()) {
      const int lastLine = std::max(0, text_.getTotalLines() - 1);
      return Coordinates(lastLine, text_.getLineMaxColumn(lastLine));
    }

    const Line& line = text_.getLineGlyphs(current.line);
    if (charIndex < static_cast<int>(line.size())) {
      isWord = IsNextWordGlyph(line, charIndex);

      if (isWord && !skip) {
        return Coordinates(current.line, text_.getCharacterColumn(current.line, charIndex));
      }

      if (!isWord) {
        skip = false;
      }

      charIndex += TextBuffer::glyphByteLength(line, charIndex);
    } else {
      charIndex = 0;
      ++current.line;
      skip = false;
      isWord = false;
    }
  }

  return current;
}

bool TextEditorCore::isOnWordBoundary(const Coordinates& at) const {
  if (at.line >= text_.getTotalLines() || at.column == 0) {
    return true;
  }

  const Line& line = text_.getLineGlyphs(at.line);
  const int charIndex = text_.getCharacterIndex(at);

  if (charIndex >= static_cast<int>(line.size())) {
    return true;
  }

  const int prevGlyphStart = GlyphStartBefore(line, charIndex - 1);
  if (ClassifyGlyph(line, charIndex) != ClassifyGlyph(line, prevGlyphStart)) {
    return true;
  }

  if (colorizerEnabled_) {
    return line[charIndex].colorIndex != line[prevGlyphStart].colorIndex;
  }

  return false;
}

RcString TextEditorCore::getWordUnderCursor() const {
  const Coordinates coords(getCursorPosition().line, std::max(getCursorPosition().column - 1, 0));
  return getWordAt(coords);
}

RcString TextEditorCore::getWordAt(const Coordinates& coords) const {
  const Coordinates start = findWordStart(coords);
  const Coordinates end = findWordEnd(coords);

  std::string result;
  const Line& line = text_.getLineGlyphs(coords.line);
  const int startIndex = text_.getCharacterIndex(start);
  const int endIndex = text_.getCharacterIndex(end);

  for (int i = startIndex; i < endIndex; ++i) {
    result.push_back(line[i].character);
  }

  return RcString(result);
}

Coordinates TextEditorCore::findFirst(std::string_view searchText, const Coordinates& start) const {
  const int totalLines = text_.getTotalLines();

  if (start.line < 0 || start.line >= totalLines) {
    return Coordinates(totalLines, 0);
  }

  const std::string text = getText();
  const std::size_t startOffset = text_.getByteOffset(start);
  const std::string_view textView(text.data() + startOffset, text.size() - startOffset);

  size_t found = StringUtils::Find(textView, searchText);

  while (found != std::string::npos) {
    const Coordinates current = text_.getCoordinatesAtByteOffset(startOffset + found);

    // Check if this is a word boundary match
    if (getWordAt(current) == searchText) {
      return current;
    }

    found = textView.find(searchText, found + 1);
  }

  return Coordinates(totalLines, 0);
}

// ---------------------------------------------------------------------------
// Selection + cursor
// ---------------------------------------------------------------------------

void TextEditorCore::applySelection(const Coordinates& start, const Coordinates& end,
                                    SelectionMode mode, bool updateInteractiveBounds) {
  const auto oldSelStart = state_.selectionStart;
  const auto oldSelEnd = state_.selectionEnd;

  state_.selectionStart = sanitizeCoordinates(start);
  state_.selectionEnd = sanitizeCoordinates(end);

  if (state_.selectionStart > state_.selectionEnd) {
    std::swap(state_.selectionStart, state_.selectionEnd);
  }

  switch (mode) {
    case SelectionMode::Normal: break;

    case SelectionMode::Word: {
      state_.selectionStart = findWordStart(state_.selectionStart);
      if (!isOnWordBoundary(state_.selectionEnd)) {
        state_.selectionEnd = findWordEnd(findWordStart(state_.selectionEnd));
      }
      break;
    }

    case SelectionMode::Line: {
      const auto lineNo = state_.selectionEnd.line;
      state_.selectionStart = Coordinates(state_.selectionStart.line, 0);
      state_.selectionEnd = Coordinates(lineNo, text_.getLineMaxColumn(lineNo));
      break;
    }
  }

  if (updateInteractiveBounds) {
    // Mirror the new bounds onto `interactiveStart_/End_` so subsequent
    // shifted arrow-key moves can extend or contract the selection
    // relative to the right anchor. Without this, callers that build a
    // selection via `setSelection()` (programmatic select, find/
    // replace, "select word" double-click, etc.) and then expect a
    // shifted arrow to grow or shrink it from the cursor side would
    // see the move logic treat the old selection as if it didn't
    // exist - see the `ShiftLeftContractsSelection` regression test.
    interactiveStart_ = state_.selectionStart;
    interactiveEnd_ = state_.selectionEnd;
  }

  if (state_.selectionStart != oldSelStart || state_.selectionEnd != oldSelEnd) {
    cursorPositionChanged_ = true;
  }

  // Update replace index for find/replace functionality
  replaceIndex_ = 0;
  for (size_t ln = 0; ln < state_.cursorPosition.line; ln++) {
    replaceIndex_ += text_.getLineCharacterCount(ln) + 1;
  }
  replaceIndex_ += state_.cursorPosition.column;
}

void TextEditorCore::setSelection(const Coordinates& start, const Coordinates& end,
                                  SelectionMode mode) {
  applySelection(start, end, mode, true);
}

void TextEditorCore::setInteractiveSelection(const Coordinates& start, const Coordinates& end,
                                             SelectionMode mode) {
  const Coordinates sanitizedStart = sanitizeCoordinates(start);
  const Coordinates sanitizedEnd = sanitizeCoordinates(end);

  applySelection(sanitizedStart, sanitizedEnd, mode, false);
  interactiveStart_ = sanitizedStart;
  interactiveEnd_ = sanitizedEnd;
}

void TextEditorCore::setCursorPosition(const Coordinates& position) {
  if (state_.cursorPosition != position) {
    state_.cursorPosition = position;
    cursorPositionChanged_ = true;
    scrollToCursor_ = true;
  }
}

void TextEditorCore::setSelectionStart(const Coordinates& position) {
  state_.selectionStart = sanitizeCoordinates(position);

  if (state_.selectionStart > state_.selectionEnd) {
    std::swap(state_.selectionStart, state_.selectionEnd);
  }
}

void TextEditorCore::setSelectionEnd(const Coordinates& position) {
  state_.selectionEnd = sanitizeCoordinates(position);

  if (state_.selectionStart > state_.selectionEnd) {
    std::swap(state_.selectionStart, state_.selectionEnd);
  }
}

bool TextEditorCore::hasSelection() const {
  return state_.selectionEnd > state_.selectionStart;
}

void TextEditorCore::selectWordUnderCursor() {
  const auto cursorPos = getCursorPosition();
  setSelection(findWordStart(cursorPos), findWordEnd(cursorPos));
}

void TextEditorCore::selectAll() {
  setSelection(Coordinates(0, 0), Coordinates(text_.getTotalLines(), 0));
}

// ---------------------------------------------------------------------------
// Editing (insertText / deleteSelection / enterCharacter / backspace / delete)
// ---------------------------------------------------------------------------

void TextEditorCore::insertText(std::string_view text, bool indent) {
  // Build a single undo record that covers both the selection
  // deletion (if any) and the new text insertion. An empty `text`
  // with a non-empty selection becomes a pure delete (the natural
  // "replace selection with nothing" form); an empty `text` with no
  // selection is a no-op and skips the undo entry entirely.
  //
  // Pre-refactor (before this fix), this function silently early-
  // returned on empty text and never deleted the existing selection
  // before inserting non-empty text either, so every `insertText`
  // call was effectively dropping selections on the floor and never
  // landing in the undo buffer. See the `TextEditorTests`
  // `InsertTextWithSelection` / `DeleteMultipleSelectionsSuccessively`
  // / `UndoMultipleOperations` regression tests.
  UndoRecord record;
  record.before = state_;

  if (hasSelection()) {
    record.removed = getSelectedText();
    record.removedStart = state_.selectionStart;
    record.removedEnd = state_.selectionEnd;
    deleteSelection();
  }

  if (!text.empty()) {
    auto pos = getActualCursorCoordinates();
    record.added = std::string(text);
    record.addedStart = pos;

    const int insertedLines = insertTextAt(pos, text, indent);

    setSelection(pos, pos);
    setCursorPosition(pos);

    record.addedEnd = pos;
    colorize(record.addedStart.line - 1, insertedLines + 2);
  }

  if (record.added.empty() && record.removed.empty()) {
    // Nothing actually happened - don't pollute the undo stack.
    return;
  }

  record.after = state_;
  recordSourceEditIntent(record, SourceEditIntentKind::Unknown);
  addUndo(record);
  textChanged_ = true;
  fireContentUpdate();
}

void TextEditorCore::deleteSelection() {
  UTILS_RELEASE_ASSERT(state_.selectionEnd >= state_.selectionStart);

  if (state_.selectionEnd == state_.selectionStart) {
    return;
  }

  deleteRange(state_.selectionStart, state_.selectionEnd);

  setSelection(state_.selectionStart, state_.selectionStart);
  setCursorPosition(state_.selectionStart);
  colorize(state_.selectionStart.line, 1);
}

void TextEditorCore::handleNewLine(UndoState& state, const Coordinates& coord, bool smartIndent) {
  Line& newLine = insertLine(coord.line, coord.column);
  // `insertLine()` calls `lines_.insert()`, which can reallocate the line storage
  // (`lines_` is a `std::vector<Line>`). Fetch the source line *after* it - holding a `Line&`
  // across `insertLine()` was a use-after-realloc that crashed on Enter with smartIndent. The
  // line at `coord.line` is the (now-truncated) head of the split, which is what the auto-indent
  // copy reads.
  const Line& line = text_.getLineGlyphs(coord.line);

  // Auto indentation
  size_t whitespaceSize = 0;
  std::string added = "\n";
  if (languageDefinition_.autoIndentation && smartIndent) {
    for (size_t i = 0;
         i < line.size() && IsAscii(line[i].character) && std::isblank(line[i].character); ++i) {
      ++whitespaceSize;
      newLine.insert(newLine.begin(), line[i]);
      added.push_back(line[i].character);
    }
  }

  // Update cursor and state
  setCursorPosition(
      Coordinates(coord.line + 1, text_.getCharacterColumn(coord.line + 1, whitespaceSize)));

  state.record.added = added;
}

void TextEditorCore::handleRegularCharacter(UndoState& state, const Coordinates& coord,
                                            char32_t character) {
  // Determine where to insert the new character(s)
  int charIndex = text_.getCharacterIndex(coord);
  std::string added;

  // Special handling for tab character if typed alone
  if (character == '\t') {
    text_.mutateLine(coord.line, [&](Line& line) {
      if (insertSpaces_) {
        // Insert `tabSize_` spaces
        line.insert(line.begin() + charIndex, tabSize_, Glyph(' ', ColorIndex::Default));
        added.append(tabSize_, ' ');
      } else {
        // Insert a single '\t' character
        line.insert(line.begin() + charIndex, Glyph('\t', ColorIndex::Default));
        added.push_back('\t');
      }
    });

    // Move cursor right by tab size if spaces, else by 1
    state_.cursorPosition.column += insertSpaces_ ? tabSize_ : 1;

    // Record undo state
    state.record.added = added;
    scrollToCursor_ = true;
    return;
  }

  // For other characters, convert to UTF-8
  char buf[5] = {};
  textCharToUtf8(buf, character);
  std::string_view chars(buf);

  // Insert the character(s) at the current cursor position
  text_.mutateLine(coord.line, [&](Line& line) {
    for (char ch : chars) {
      line.insert(line.begin() + charIndex++, Glyph(ch, ColorIndex::Default));
      added.push_back(ch);
    }
  });

  // Update cursor position
  const int advance = static_cast<int>(chars.size());
  state_.cursorPosition = Coordinates(coord.line, coord.column + advance);

  // Record what was added for undo
  state.record.added = added;

  // Ensure the cursor is visible
  scrollToCursor_ = true;
}

void TextEditorCore::enterCharacter(char32_t character, bool shift) {
  UndoState state;
  state.record.before = state_;

  // Handle selection
  if (hasSelection()) {
    if (character == '\t') {
      handleMultiLineTab(state, shift);
      return;
    } else {
      state.record.removed = getSelectedText();
      state.record.removedStart = state_.selectionStart;
      state.record.removedEnd = state_.selectionEnd;
      deleteSelection();
    }
  }

  state.insertPos = getActualCursorCoordinates();
  state.record.addedStart = state.insertPos;

  // Handle different character types
  if (character == '\n') {
    handleNewLine(state, state.insertPos, smartIndent_);
  } else {
    handleRegularCharacter(state, state.insertPos, character);
  }

  // Update autocomplete
  if (activeAutocomplete_ && IsAutocompleteTriggerCharacter(character)) {
    requestAutocomplete();
  }

  // Update change tracking
  updateChangeTracking();

  // Finalize changes
  textChanged_ = true;
  fireContentUpdate();

  state.record.addedEnd = getActualCursorCoordinates();
  state.record.after = state_;
  recordSourceEditIntent(state.record, SourceEditIntentKind::Unknown);
  addUndo(state.record);

  colorize(state.insertPos.line - 1, 3);

  // Ensure cursor is visible after entering a character
  scrollToCursor_ = true;

  // Shell hook for function-declaration tooltips. Brace completion also
  // used to live in the shell as `handleBraceCompletion`; its logic is
  // self-contained so it now runs inline below.
  if (functionTooltipHook) {
    functionTooltipHook(character, state.insertPos);
  }

  // Brace completion (moved from `TextEditor::handleBraceCompletion`).
  if (completeBraces_) {
    char32_t closingChar = 0;
    switch (character) {
      case '{':
        enterCharacter('\n', false);
        closingChar = '}';
        break;
      case '(': closingChar = ')'; break;
      case '[': closingChar = ']'; break;
      default: break;
    }

    if (closingChar != 0) {
      enterCharacter(closingChar, false);

      auto cursorPos = state_.cursorPosition;
      cursorPos.column--;
      setCursorPosition(cursorPos);
    }
  }
}

void TextEditorCore::updateChangeTracking() {
  if (!scrollbarMarkers_) {
    return;
  }

  const int currentLine = state_.cursorPosition.line;
  if (std::find(changedLines_.begin(), changedLines_.end(), currentLine) == changedLines_.end()) {
    changedLines_.push_back(currentLine);
  }
}

void TextEditorCore::handleMultiLineTab(UndoState& state, bool shift) {
  auto start = state_.selectionStart;
  auto end = state_.selectionEnd;
  const auto originalEnd = end;

  if (start > end) {
    std::swap(start, end);
  }

  // Adjust selection to full lines
  start.column = 0;
  if (end.column == 0 && end.line > 0) {
    end.line--;
  }

  if (end.line >= text_.getTotalLines()) {
    end.line = text_.getTotalLines() == 0 ? 0 : text_.getTotalLines() - 1;
  }
  end.column = text_.getLineMaxColumn(end.line);

  // Store undo state
  state.record.removedStart = start;
  state.record.removedEnd = end;
  state.record.removed = getText(start, end);

  bool modified = false;
  for (int i = start.line; i <= end.line; i++) {
    text_.mutateLine(i, [&](Line& line) {
      if (shift) {
        if (!line.empty()) {
          if (line.front().character == '\t') {
            line.erase(line.begin());
            modified = true;
          } else {
            for (int j = 0; j < tabSize_ && !line.empty() && line.front().character == ' '; j++) {
              line.erase(line.begin());
              modified = true;
            }
          }
        }
      } else {
        if (insertSpaces_) {
          line.insert(line.begin(), tabSize_, Glyph(' ', ColorIndex::Background));
        } else {
          line.insert(line.begin(), Glyph('\t', ColorIndex::Background));
        }
        modified = true;
      }
    });
  }

  if (modified) {
    state.record.addedStart = Coordinates(start.line, text_.getCharacterColumn(start.line, 0));

    // Update selection
    Coordinates rangeEnd;
    if (originalEnd.column != 0) {
      end = Coordinates(end.line, text_.getLineMaxColumn(end.line));
      rangeEnd = end;
      state.record.added = getText(start, end);
    } else {
      end = Coordinates(originalEnd.line, 0);
      rangeEnd = Coordinates(end.line - 1, text_.getLineMaxColumn(end.line - 1));
      state.record.added = getText(start, rangeEnd);
    }

    state.record.addedEnd = rangeEnd;
    state.record.after = state_;

    state_.selectionStart = start;
    state_.selectionEnd = end;
    fireContentUpdate();
    requestEnsureCursorVisible();
  }
}

// ---------------------------------------------------------------------------
// Navigation
// ---------------------------------------------------------------------------

void TextEditorCore::moveUp(int amount, bool select) {
  const auto oldPos = state_.cursorPosition;
  state_.cursorPosition.line = std::max(0, state_.cursorPosition.line - amount);

  if (oldPos != state_.cursorPosition) {
    cursorPositionChanged_ = true;
    if (select) {
      if (oldPos == interactiveStart_) {
        interactiveStart_ = state_.cursorPosition;
      } else if (oldPos == interactiveEnd_) {
        interactiveEnd_ = state_.cursorPosition;
      } else {
        interactiveStart_ = state_.cursorPosition;
        interactiveEnd_ = oldPos;
      }
    } else {
      interactiveStart_ = interactiveEnd_ = state_.cursorPosition;
    }

    setSelection(interactiveStart_, interactiveEnd_);
    scrollToCursor_ = true;
  }
}

void TextEditorCore::moveDown(int amount, bool select) {
  UTILS_RELEASE_ASSERT(state_.cursorPosition.column >= 0);

  const auto oldPos = state_.cursorPosition;
  state_.cursorPosition.line =
      std::max(0, std::min(text_.getTotalLines() - 1, state_.cursorPosition.line + amount));

  if (state_.cursorPosition != oldPos) {
    cursorPositionChanged_ = true;
    if (select) {
      if (oldPos == interactiveEnd_) {
        interactiveEnd_ = state_.cursorPosition;
      } else if (oldPos == interactiveStart_) {
        interactiveStart_ = state_.cursorPosition;
      } else {
        interactiveStart_ = oldPos;
        interactiveEnd_ = state_.cursorPosition;
      }
    } else {
      interactiveStart_ = interactiveEnd_ = state_.cursorPosition;
    }

    setSelection(interactiveStart_, interactiveEnd_);
    scrollToCursor_ = true;
  }
}

void TextEditorCore::moveLeft(int amount, bool select, bool wordMode) {
  auto oldPos = state_.cursorPosition;

  while (amount-- > 0) {
    if (wordMode) {
      state_.cursorPosition = previousWordStart(state_.cursorPosition);
    } else if (state_.cursorPosition.column > 0) {
      // Move left within line
      state_.cursorPosition.column--;
    } else {
      // Move to end of previous line if exists
      if (state_.cursorPosition.line > 0) {
        state_.cursorPosition.line--;
        state_.cursorPosition.column = text_.getLineMaxColumn(state_.cursorPosition.line);
      }
    }
  }

  if (state_.cursorPosition != oldPos) {
    cursorPositionChanged_ = true;
  }

  if (select) {
    if (oldPos == interactiveStart_) {
      interactiveStart_ = state_.cursorPosition;
    } else if (oldPos == interactiveEnd_) {
      interactiveEnd_ = state_.cursorPosition;
    } else {
      interactiveStart_ = state_.cursorPosition;
      interactiveEnd_ = oldPos;
    }
    setSelection(interactiveStart_, interactiveEnd_);
  } else {
    // Non-select arrow: just move the cursor; leave the selection
    // alone. Callers that want to drop the selection must do so
    // explicitly via `setSelection`. This matches the
    // `SelectionPreservesAfterMove` regression test expectation.
    interactiveStart_ = interactiveEnd_ = state_.cursorPosition;
  }

  scrollToCursor_ = true;
}

void TextEditorCore::moveRight(int amount, bool select, bool wordMode) {
  auto oldPos = state_.cursorPosition;

  while (amount-- > 0) {
    int maxCol = text_.getLineMaxColumn(state_.cursorPosition.line);
    if (wordMode) {
      state_.cursorPosition = nextWordEnd(state_.cursorPosition);
    } else if (state_.cursorPosition.column < maxCol) {
      // Move right within line
      state_.cursorPosition.column++;
    } else {
      // Move to start of next line if exists
      if (state_.cursorPosition.line < text_.getTotalLines() - 1) {
        state_.cursorPosition.line++;
        state_.cursorPosition.column = 0;
      }
    }
  }

  if (state_.cursorPosition != oldPos) {
    cursorPositionChanged_ = true;
  }

  if (select) {
    if (oldPos == interactiveEnd_) {
      interactiveEnd_ = state_.cursorPosition;
    } else if (oldPos == interactiveStart_) {
      interactiveStart_ = state_.cursorPosition;
    } else {
      interactiveStart_ = oldPos;
      interactiveEnd_ = state_.cursorPosition;
    }
    setSelection(interactiveStart_, interactiveEnd_);
  } else {
    // Non-select arrow: just move the cursor; leave the selection
    // alone. See `moveLeft` for the rationale.
    interactiveStart_ = interactiveEnd_ = state_.cursorPosition;
  }

  scrollToCursor_ = true;
}

void TextEditorCore::moveTop(bool select) {
  moveCursorTo(Coordinates(0, 0), select);
}

void TextEditorCore::moveBottom(bool select) {
  const int lastLine = std::max(0, text_.getTotalLines() - 1);
  moveCursorTo(Coordinates(lastLine, text_.getLineMaxColumn(lastLine)), select);
}

void TextEditorCore::moveHome(bool select) {
  moveCursorTo(Coordinates(state_.cursorPosition.line, 0), select);
}

void TextEditorCore::moveEnd(bool select) {
  const int line = state_.cursorPosition.line;
  moveCursorTo(Coordinates(line, text_.getLineMaxColumn(line)), select);
}

void TextEditorCore::moveCursorTo(const Coordinates& position, bool select) {
  const Coordinates oldPos = state_.cursorPosition;
  setCursorPosition(position);
  if (state_.cursorPosition == oldPos) {
    return;
  }

  if (select) {
    if (oldPos == interactiveEnd_) {
      interactiveEnd_ = state_.cursorPosition;
    } else if (oldPos == interactiveStart_) {
      interactiveStart_ = state_.cursorPosition;
    } else {
      interactiveStart_ = oldPos;
      interactiveEnd_ = state_.cursorPosition;
    }
  } else {
    interactiveStart_ = interactiveEnd_ = state_.cursorPosition;
  }
  setSelection(interactiveStart_, interactiveEnd_);
}

Coordinates TextEditorCore::previousWordStart(const Coordinates& from) const {
  if (text_.getTotalLines() == 0) {
    return from;
  }

  int line = std::clamp(from.line, 0, text_.getTotalLines() - 1);
  int index = text_.getCharacterIndex(Coordinates(line, from.column));
  // Skip the separators before the position, continuing onto earlier lines.
  while (true) {
    const Line& glyphs = text_.getLineGlyphs(line);
    index = std::min(index, static_cast<int>(glyphs.size()));
    while (index > 0) {
      const int prevStart = GlyphStartBefore(glyphs, index - 1);
      if (IsWordMovementGlyph(glyphs, prevStart)) {
        break;
      }
      index = prevStart;
    }
    if (index > 0 || line == 0) {
      break;
    }
    --line;
    index = static_cast<int>(text_.getLineGlyphs(line).size());
  }

  const Line& glyphs = text_.getLineGlyphs(line);
  while (index > 0) {
    const int prevStart = GlyphStartBefore(glyphs, index - 1);
    if (!IsWordMovementGlyph(glyphs, prevStart)) {
      break;
    }
    index = prevStart;
  }
  return Coordinates(line, text_.getCharacterColumn(line, index));
}

Coordinates TextEditorCore::nextWordEnd(const Coordinates& from) const {
  if (text_.getTotalLines() == 0) {
    return from;
  }

  const int lastLine = text_.getTotalLines() - 1;
  int line = std::clamp(from.line, 0, lastLine);
  int index = text_.getCharacterIndex(Coordinates(line, from.column));
  // Skip the separators after the position, continuing onto later lines.
  while (true) {
    const Line& glyphs = text_.getLineGlyphs(line);
    const int size = static_cast<int>(glyphs.size());
    while (index < size && !IsWordMovementGlyph(glyphs, index)) {
      index += TextBuffer::glyphByteLength(glyphs, index);
    }
    if (index < size || line == lastLine) {
      break;
    }
    ++line;
    index = 0;
  }

  const Line& glyphs = text_.getLineGlyphs(line);
  const int size = static_cast<int>(glyphs.size());
  while (index < size && IsWordMovementGlyph(glyphs, index)) {
    index += TextBuffer::glyphByteLength(glyphs, index);
  }
  return Coordinates(line, text_.getCharacterColumn(line, index));
}

// ---------------------------------------------------------------------------
// Deletion helpers + backspace / delete
// ---------------------------------------------------------------------------

void TextEditorCore::handleEndOfLineDelete(Coordinates pos, UndoRecord& undo) {
  if (pos.line == text_.getTotalLines() - 1) {
    return;
  }

  undo.removed = "\n";
  undo.removedStart = undo.removedEnd = getActualCursorCoordinates();
  advance(undo.removedEnd);

  // Merge lines
  const Line& nextLine = text_.getLineGlyphs(pos.line + 1);
  text_.mutateLine(pos.line,
                   [&](Line& line) { line.insert(line.end(), nextLine.begin(), nextLine.end()); });
  removeLine(pos.line + 1);
}

void TextEditorCore::handleMidLineDelete(Coordinates pos, UndoRecord& undo) {
  auto charIndex = text_.getCharacterIndex(pos);

  undo.removedStart = undo.removedEnd = getActualCursorCoordinates();
  undo.removedEnd.column++;
  undo.removed = getText(undo.removedStart, undo.removedEnd);

  removeFolds(undo.removedStart, undo.removedEnd);

  text_.mutateLine(pos.line, [&](Line& line) {
    auto charLen = TextBuffer::glyphByteLength(line, charIndex);
    while (charLen-- > 0 && charIndex < static_cast<int>(line.size())) {
      line.erase(line.begin() + charIndex);
    }
  });
}

void TextEditorCore::delete_() {
  if (text_.getTotalLines() == 0) {
    return;
  }

  UndoRecord undo;
  undo.before = state_;

  if (hasSelection()) {
    undo.removed = getSelectedText();
    undo.removedStart = state_.selectionStart;
    undo.removedEnd = state_.selectionEnd;
    deleteSelection();
  } else {
    auto pos = getActualCursorCoordinates();
    setCursorPosition(pos);

    if (pos.column == text_.getLineMaxColumn(pos.line)) {
      handleEndOfLineDelete(pos, undo);
    } else {
      handleMidLineDelete(pos, undo);
    }

    updateChangeTracking();
    textChanged_ = true;
    fireContentUpdate();

    colorize(pos.line, 1);
  }

  undo.after = state_;
  recordSourceEditIntent(undo, SourceEditIntentKind::Unknown);
  addUndo(undo);
}

void TextEditorCore::handleStartOfLineDelete(const Coordinates& pos, UndoRecord& undo) {
  if (pos.line == 0) {
    return;
  }

  undo.removed = "\n";
  undo.removedStart = undo.removedEnd =
      Coordinates(pos.line - 1, text_.getLineMaxColumn(pos.line - 1));
  advance(undo.removedEnd);

  const Line& line = text_.getLineGlyphs(pos.line);
  const int prevSize = text_.getLineMaxColumn(pos.line - 1);

  // Merge lines
  text_.mutateLine(pos.line - 1, [&](Line& prevLine) {
    prevLine.insert(prevLine.end(), line.begin(), line.end());
  });

  // Update error markers
  ErrorMarkers updatedMarkers;
  for (const auto& marker : errorMarkers_) {
    updatedMarkers.insert(
        {marker.first - 1 == pos.line ? marker.first - 1 : marker.first, marker.second});
  }
  errorMarkers_ = std::move(updatedMarkers);

  removeLine(pos.line);
  setCursorPosition(Coordinates(pos.line - 1, prevSize));
}

void TextEditorCore::handleMidLineBackspace(const Coordinates& pos, UndoRecord& undo) {
  // Before removing chars, detect if we're at an indentation boundary.
  if (pos.column > 0 && pos.column <= tabSize_) {
    const Line& line = text_.getLineGlyphs(pos.line);
    int charIndex = text_.getCharacterIndex(pos);
    if (insertSpaces_) {
      int startIndex = charIndex - 1;
      int countSpaces = 0;
      for (int i = 0; i < tabSize_ && startIndex - i >= 0; i++) {
        if (line[startIndex - i].character == ' ') {
          countSpaces++;
        } else {
          break;
        }
      }
      if (countSpaces == tabSize_) {
        undo.removedStart = Coordinates(pos.line, pos.column - tabSize_);
        undo.removedEnd = Coordinates(pos.line, pos.column);
        undo.removed = getText(undo.removedStart, undo.removedEnd);
        text_.mutateLine(pos.line, [&](Line& mutableLine) {
          mutableLine.erase(mutableLine.begin() + (charIndex - tabSize_),
                            mutableLine.begin() + charIndex);
        });
        setCursorPosition(Coordinates(pos.line, pos.column - tabSize_));
        return;
      }
    } else {
      int prevIndex = charIndex - 1;
      if (prevIndex >= 0 && line[prevIndex].character == '\t') {
        undo.removedStart = Coordinates(pos.line, pos.column - 1);
        undo.removedEnd = Coordinates(pos.line, pos.column);
        undo.removed = "\t";
        text_.mutateLine(pos.line, [&](Line& mutableLine) {
          mutableLine.erase(mutableLine.begin() + prevIndex);
        });
        setCursorPosition(Coordinates(pos.line, pos.column - 1));
        return;
      }
    }
  }

  const Line& line = text_.getLineGlyphs(pos.line);

  // Find the character cluster to remove
  const int charIndex = GlyphStartBefore(line, text_.getCharacterIndex(pos) - 1);

  int charLen = TextBuffer::glyphByteLength(line, charIndex);
  int endIndex = std::min(charIndex + charLen, static_cast<int>(line.size()));

  // Calculate column positions before and after the character
  int preColumn = text_.getCharacterColumn(pos.line, charIndex);
  int postColumn = text_.getCharacterColumn(pos.line, endIndex);
  int remSize = postColumn - preColumn;

  // Set undo information
  undo.removedStart = Coordinates(pos.line, preColumn);
  undo.removedEnd = Coordinates(pos.line, postColumn);
  undo.removed = getText(undo.removedStart, undo.removedEnd);

  // Remove the character cluster
  text_.mutateLine(pos.line, [&](Line& mutableLine) {
    mutableLine.erase(mutableLine.begin() + charIndex, mutableLine.begin() + endIndex);
  });

  // Move cursor back by exactly remSize columns
  setCursorPosition(Coordinates(pos.line, pos.column - remSize));
}

void TextEditorCore::backspace() {
  if (text_.getTotalLines() == 0) {
    return;
  }

  UndoRecord undo;
  undo.before = state_;

  if (hasSelection()) {
    undo.removed = getSelectedText();
    undo.removedStart = state_.selectionStart;
    undo.removedEnd = state_.selectionEnd;
    deleteSelection();
  } else {
    auto pos = getActualCursorCoordinates();
    setCursorPosition(pos);

    if (state_.cursorPosition.column == 0) {
      handleStartOfLineDelete(pos, undo);
    } else {
      handleMidLineBackspace(pos, undo);
    }

    updateChangeTracking();
    textChanged_ = true;
    fireContentUpdate();

    requestEnsureCursorVisible();
    colorize(state_.cursorPosition.line, 1);
  }

  undo.after = state_;
  recordSourceEditIntent(undo, SourceEditIntentKind::Unknown);
  addUndo(undo);

  if (activeAutocomplete_) {
    requestAutocomplete();
  }
}

// ---------------------------------------------------------------------------
// setText
// ---------------------------------------------------------------------------

void TextEditorCore::setText(std::string_view text, bool preserveScroll) {
  // Clear existing state
  foldBegin_.clear();
  foldEnd_.clear();
  foldSorted_ = false;
  undoBuffer_.clear();
  undoIndex_ = 0;
  pendingSourceEditIntents_.clear();

  text_.setText(text);

  // The cursor and selection still address the previous buffer. Clamp them into the new one so a
  // later edit of the selection never hands the buffer a coordinate past its text.
  const EditorState previousState = state_;
  state_.cursorPosition = sanitizeCoordinates(state_.cursorPosition);
  state_.selectionStart = sanitizeCoordinates(state_.selectionStart);
  state_.selectionEnd = sanitizeCoordinates(state_.selectionEnd);
  interactiveStart_ = sanitizeCoordinates(interactiveStart_);
  interactiveEnd_ = sanitizeCoordinates(interactiveEnd_);
  if (state_.cursorPosition != previousState.cursorPosition ||
      state_.selectionStart != previousState.selectionStart ||
      state_.selectionEnd != previousState.selectionEnd) {
    cursorPositionChanged_ = true;
  }

  // Update editor state
  textChanged_ = true;
  // Only request scroll-to-top for "loaded a different document" calls.
  // In-place edits like the canvas→text writeback pass `preserveScroll`
  // so the user's view doesn't snap back to line 0 every time they
  // drag a shape.
  if (!preserveScroll) {
    scrollToTop_ = true;
  }

  detectIndentationStyle();
  colorize();
}

void TextEditorCore::applyExternalSourceEdit(std::size_t offset, std::size_t removedLength,
                                             std::string_view replacement) {
  const std::string currentText = text_.getText();
  UTILS_RELEASE_ASSERT(offset <= currentText.size());
  UTILS_RELEASE_ASSERT(removedLength <= currentText.size() - offset);

  const std::size_t cursorOffset = text_.getByteOffset(sanitizeCoordinates(state_.cursorPosition));
  const std::size_t selectionStartOffset =
      text_.getByteOffset(sanitizeCoordinates(state_.selectionStart));
  const std::size_t selectionEndOffset =
      text_.getByteOffset(sanitizeCoordinates(state_.selectionEnd));

  const Coordinates editStart = text_.getCoordinatesAtByteOffset(offset);
  const Coordinates editEnd = text_.getCoordinatesAtByteOffset(offset + removedLength);
  deleteRange(editStart, editEnd);

  Coordinates insertEnd = editStart;
  int insertedLines = 0;
  if (!replacement.empty()) {
    insertedLines = insertTextAt(insertEnd, replacement, /*indent=*/false);
  }

  colorize(editStart.line - 1, insertedLines + 2);
  const std::size_t insertedLength = replacement.size();
  state_.cursorPosition = text_.getCoordinatesAtByteOffset(MapExternalSourceEditOffset(
      cursorOffset, offset, removedLength, insertedLength, SourceEditBoundaryBias::Before));
  state_.selectionStart = text_.getCoordinatesAtByteOffset(MapExternalSourceEditOffset(
      selectionStartOffset, offset, removedLength, insertedLength,
      SelectionEndpointBias(selectionStartOffset, selectionStartOffset, selectionEndOffset)));
  state_.selectionEnd = text_.getCoordinatesAtByteOffset(MapExternalSourceEditOffset(
      selectionEndOffset, offset, removedLength, insertedLength,
      SelectionEndpointBias(selectionEndOffset, selectionStartOffset, selectionEndOffset)));
  interactiveStart_ = state_.selectionStart;
  interactiveEnd_ = state_.selectionEnd;
  cursorPositionChanged_ = true;

  textChanged_ = false;
  changedLines_.clear();
  pendingSourceEditIntents_.clear();
  // Text undo records hold coordinates in the text before this edit; replaying one afterwards
  // would delete or insert at positions the new text may not have. Drop them, as setText does.
  undoBuffer_.clear();
  undoIndex_ = 0;
}

// ---------------------------------------------------------------------------
// Tab size
// ---------------------------------------------------------------------------

void TextEditorCore::setTabSize(int size) {
  tabSize_ = std::clamp(size, 0, 32);
}

// ---------------------------------------------------------------------------
// Indentation detection
// ---------------------------------------------------------------------------

void TextEditorCore::detectIndentationStyle() {
  int tabCount = 0;
  int spaceCount = 0;
  std::vector<int> indentLevels;
  int linesChecked = std::min<int>(text_.getTotalLines(), 50);

  for (int i = 0; i < linesChecked; ++i) {
    const Line& line = text_.getLineGlyphs(i);
    int leadingSpaces = 0;
    int leadingTabs = 0;
    for (auto& g : line) {
      if (g.character == ' ') {
        leadingSpaces++;
      } else if (g.character == '\t') {
        leadingTabs++;
      } else {
        break;
      }
    }

    // Count total spaces/tabs to guess mode
    spaceCount += leadingSpaces;
    tabCount += leadingTabs;

    // Collect indentation levels for guessing tab size if using spaces
    if (leadingTabs == 0 && leadingSpaces > 0) {
      indentLevels.push_back(leadingSpaces);
    }
  }

  // Decide indent mode
  if (tabCount > spaceCount) {
    indentMode_ = IndentMode::Tabs;
    insertSpaces_ = false;
  } else {
    indentMode_ = IndentMode::Spaces;
    insertSpaces_ = true;

    // If we have indentation levels, find gcd for tab size guess
    if (!indentLevels.empty()) {
      auto gcd = [](int a, int b) {
        while (b != 0) {
          int t = a % b;
          a = b;
          b = t;
        }
        return a;
      };

      int computedTabSize = indentLevels[0];
      for (size_t i = 1; i < indentLevels.size(); ++i) {
        computedTabSize = gcd(computedTabSize, indentLevels[i]);
        if (computedTabSize < 2) {
          computedTabSize = 4;
          break;
        }
      }
      tabSize_ = std::max(1, computedTabSize);
    } else {
      tabSize_ = 4;
    }
  }
}

// ---------------------------------------------------------------------------
// Syntax highlighting
// ---------------------------------------------------------------------------

void TextEditorCore::colorize(int fromLine, int lines) {
  const int toLine =
      lines == -1 ? text_.getTotalLines() : std::min<int>(text_.getTotalLines(), fromLine + lines);

  colorRangeMin_ = std::min(colorRangeMin_, fromLine);
  colorRangeMax_ = std::max(colorRangeMax_, toLine);
  colorRangeMin_ = std::max(0, colorRangeMin_);
  colorRangeMax_ = std::max(colorRangeMin_, colorRangeMax_);
  svgColorsDirty_ = true;
  checkComments_ = true;
}

void TextEditorCore::colorizeRange(int fromLine, int toLine) {
  if (!colorizerEnabled_) {
    return;
  }
  int first = std::max(0, fromLine);
  int last = std::min(text_.getTotalLines(), toLine);
  if (first >= last) {
    return;
  }
  if (languageDefinition_.name == "SVG") {
    prepareSvgCssColors(first, last);
  }
  colorizeLanguageRange(first, last);
}

namespace {
void SetLanguageColor(Glyph& glyph, ColorIndex color, bool preserveCss) {
  if (!preserveCss || !glyph.hasCssColor) {
    glyph.colorIndex = preserveCss && glyph.svgMarkupColor != 0
                           ? static_cast<ColorIndex>(glyph.svgMarkupColor)
                           : color;
  }
}

ColorIndex SourceIdentifierColor(const LanguageDefinition& language, std::string_view token) {
  std::string name(token);
  if (!language.caseSensitive) {
    std::transform(name.begin(), name.end(), name.begin(),
                   [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
  }
  if (language.keywords.contains(name)) {
    return ColorIndex::Keyword;
  }
  return language.identifiers.contains(name) ? ColorIndex::KnownIdentifier : ColorIndex::Identifier;
}
}  // namespace

void TextEditorCore::colorizeLanguageRange(int fromLine, int toLine) {
  const bool preserveCss = languageDefinition_.name == "SVG";
  std::string buffer;

  for (int i = fromLine; i < toLine; ++i) {
    const std::span<Glyph> line = text_.getLineGlyphsSpanMutable(i);

    // Build buffer from line
    buffer.resize(line.size());
    for (size_t j = 0; j < line.size(); ++j) {
      buffer[j] = line[j].character;
      SetLanguageColor(line[j], ColorIndex::Default, preserveCss);
    }

    const char* current = buffer.data();
    const char* end = current + buffer.size();

    while (current != end) {
      const char* tokenBegin = nullptr;
      const char* tokenEnd = nullptr;
      ColorIndex tokenColor = ColorIndex::Default;
      if (!languageDefinition_.tokenize ||
          !languageDefinition_.tokenize(current, end, tokenBegin, tokenEnd, tokenColor)) {
        ++current;
        continue;
      }

      // Process token
      const size_t tokenLength = tokenEnd - tokenBegin;
      if (tokenColor == ColorIndex::Identifier) {
        tokenColor =
            SourceIdentifierColor(languageDefinition_, std::string_view(tokenBegin, tokenLength));
      }

      // Apply color to token
      const size_t offset = tokenBegin - buffer.data();
      for (size_t j = 0; j < tokenLength; ++j) {
        SetLanguageColor(line[offset + j], tokenColor, preserveCss);
      }

      current = tokenEnd;
    }
  }
}

namespace {

// Membership travels with glyphs through insertions and deletions. A markup edit may turn
// later, untouched lines back into XML (or into CSS) without editing a byte on those lines.
bool UpdateCssMembership(std::span<Glyph> line, std::size_t start,
                         std::span<const CssSourceRegion> regions, std::size_t& regionIndex) {
  bool changed = false;
  for (auto& glyph : line) {
    while (regionIndex < regions.size() && regions[regionIndex].endOffset <= start) {
      ++regionIndex;
    }
    const unsigned char kind =
        regionIndex < regions.size() && regions[regionIndex].startOffset <= start
            ? 1 + static_cast<unsigned char>(regions[regionIndex].kind)
            : 0;
    if (glyph.cssRegionKind != kind) {
      changed = true;
      glyph.hasCssColor = false;
    }
    glyph.cssRegionKind = kind;
    ++start;
  }
  return changed;
}

void PaintCssSpan(TextBuffer& text, const std::vector<std::size_t>& lineStarts,
                  const CssColorSpan& span, bool painted = true) {
  const auto afterStart = std::upper_bound(lineStarts.begin(), lineStarts.end(), span.startOffset);
  const auto first = static_cast<std::size_t>(afterStart - lineStarts.begin() - 1);
  for (std::size_t i = first; i < lineStarts.size() && lineStarts[i] < span.endOffset; ++i) {
    const std::span<Glyph> line = text.getLineGlyphsSpanMutable(static_cast<int>(i));
    const std::size_t begin = std::max(span.startOffset, lineStarts[i]) - lineStarts[i];
    const std::size_t end = std::min(line.size(), span.endOffset - lineStarts[i]);
    for (std::size_t column = begin; column < end; ++column) {
      line[column].hasCssColor = painted;
      line[column].colorIndex = span.color;
    }
  }
}

}  // namespace

namespace {
// XMLTokenizer supplies source-ordered spans. Advance over each glyph once, even in a
// single-line document with many attributes. CSS overrides still take precedence.
class MarkupColorCursor {
public:
  explicit MarkupColorCursor(TextBuffer& buffer) : buffer_(buffer) {}
  void paint(CssColorSpan span, int& first, int& last) {
    while (line_ < buffer_.getTotalLines() && start_ < span.endOffset) {
      const std::span<Glyph> glyphs = buffer_.getLineGlyphsSpanMutable(line_);
      const auto end = start_ + glyphs.size();
      const auto color = static_cast<std::uint8_t>(span.color);
      for (auto i = std::max(start_, span.startOffset); i < std::min(end, span.endOffset); ++i) {
        auto& glyph = glyphs[i - start_];
        if (glyph.svgMarkupColor != color) {
          glyph.svgMarkupColor = color;
          first = std::min(first, line_);
          last = std::max(last, line_ + 1);
        }
      }
      if (span.endOffset <= end) {
        break;
      }
      start_ = end + 1;
      ++line_;
    }
  }

private:
  TextBuffer& buffer_;
  int line_ = 0;
  std::size_t start_ = 0;
};
}  // namespace

void TextEditorCore::prepareSvgCssColors(int& fromLine, int& toLine) {
  const std::string source = text_.getText();
  MarkupColorCursor markup(text_);
  const auto regions = FindSvgCssSourceRegions(
      source, [&](CssColorSpan span) { markup.paint(span, fromLine, toLine); });
  std::vector<std::size_t> lineStarts;
  lineStarts.reserve(text_.getTotalLines());
  std::size_t start = 0;
  std::size_t regionIndex = 0;
  for (int i = 0; i < text_.getTotalLines(); ++i) {
    const std::span<Glyph> line = text_.getLineGlyphsSpanMutable(i);
    lineStarts.push_back(start);
    if (UpdateCssMembership(line, start, regions, regionIndex)) {
      fromLine = std::min(fromLine, i);
      toLine = std::max(toLine, i + 1);
    }
    start += line.size() + 1;
  }

  const std::size_t first = lineStarts[fromLine];
  const std::size_t last = toLine == text_.getTotalLines() ? source.size() : lineStarts[toLine];
  for (const auto& region : regions) {
    if (region.startOffset < region.endOffset && region.startOffset < last &&
        first < region.endOffset) {
      // Markup gaps such as comments may have replaced formerly painted CSS bytes.
      PaintCssSpan(text_, lineStarts, {region.startOffset, region.endOffset, ColorIndex::Default},
                   false);
      const auto lineAt = [&](std::size_t offset) {
        return static_cast<int>(std::upper_bound(lineStarts.begin(), lineStarts.end(), offset) -
                                lineStarts.begin() - 1);
      };
      fromLine = std::min(fromLine, lineAt(region.startOffset));
      toLine = std::max(toLine, lineAt(region.endOffset - 1) + 1);
      ClassifySvgCssRegion(source, region,
                           [&](CssColorSpan span) { PaintCssSpan(text_, lineStarts, span); });
    }
  }
}

void TextEditorCore::colorizePendingLines() {
  colorRangeMax_ = std::min(colorRangeMax_, text_.getTotalLines());
  if (colorRangeMin_ < colorRangeMax_) {
    // Refresh the CSS overlay once per edit. Later XML batches preserve those glyph colors.
    if (svgColorsDirty_ && languageDefinition_.name == "SVG") {
      prepareSvgCssColors(colorRangeMin_, colorRangeMax_);
      svgColorsDirty_ = false;
    }
    const int increment = (languageDefinition_.tokenize == nullptr) ? 10 : 10000;
    const int to = std::min(colorRangeMin_ + increment, colorRangeMax_);
    colorizeLanguageRange(colorRangeMin_, to);
    colorRangeMin_ = to;

    if (colorRangeMax_ == colorRangeMin_) {
      colorRangeMin_ = std::numeric_limits<int>::max();
      colorRangeMax_ = 0;
    }
  }
}

void TextEditorCore::colorizeInternal() {
  if (text_.getTotalLines() == 0 || !colorizerEnabled_) {
    return;
  }

  if (checkComments_) {
    const auto endLine = text_.getTotalLines();
    size_t commentStartLine = endLine;
    size_t commentStartIndex = 0;
    bool withinString = false;
    bool withinSingleLineComment = false;
    bool concatenate = false;  // '\' at end of line
    std::string lineText;

    for (size_t currentLine = 0; currentLine < endLine;) {
      const std::span<Glyph> line = text_.getLineGlyphsSpanMutable(static_cast<int>(currentLine));
      if (line.empty()) {
        currentLine++;
        continue;
      }

      lineText.resize(line.size());
      for (size_t i = 0; i < line.size(); ++i) {
        lineText[i] = line[i].character;
      }
      const std::string_view lineView(lineText);

      for (size_t currentIndex = 0; currentIndex < line.size();) {
        if (currentIndex == 0 && !concatenate) {
          withinSingleLineComment = false;
        }

        auto& glyph = line[currentIndex];
        const char c = glyph.character;

        concatenate = (currentIndex == line.size() - 1 && c == '\\');

        const bool inComment =
            (commentStartLine < currentLine ||
             (commentStartLine == currentLine && commentStartIndex <= currentIndex));

        if (withinString) {
          glyph.isMultiLineComment = inComment;

          if (c == '\"') {
            if (currentIndex + 1 < line.size() && line[currentIndex + 1].character == '\"') {
              currentIndex++;
              if (currentIndex < line.size()) {
                line[currentIndex].isMultiLineComment = inComment;
              }
            } else {
              withinString = false;
            }
          } else if (c == '\\') {
            currentIndex++;
            if (currentIndex < line.size()) {
              line[currentIndex].isMultiLineComment = inComment;
            }
          }
        } else {
          if (c == '\"') {
            withinString = true;
            glyph.isMultiLineComment = inComment;
          } else {
            const bool startsMultiLineComment =
                !withinSingleLineComment &&
                matchesCommentStart(lineView, currentIndex, languageDefinition_.commentStart);
            if (startsMultiLineComment) {
              commentStartLine = currentLine;
              commentStartIndex = currentIndex;
            } else if (!languageDefinition_.singleLineComment.empty() &&
                       matchesCommentStart(lineView, currentIndex,
                                           languageDefinition_.singleLineComment)) {
              withinSingleLineComment = true;
            }

            glyph.isMultiLineComment = inComment || startsMultiLineComment;
            glyph.isComment = withinSingleLineComment;

            if (matchesCommentEnd(lineView, currentIndex, languageDefinition_.commentEnd)) {
              commentStartLine = endLine;
              commentStartIndex = 0;
            }
          }
        }

        currentIndex += TextBuffer::glyphByteLength(line, currentIndex);
      }
      currentLine++;
    }
    checkComments_ = false;
  }

  colorizePendingLines();
}

// ---------------------------------------------------------------------------
// Hook helpers
// ---------------------------------------------------------------------------

void TextEditorCore::requestEnsureCursorVisible() {
  if (ensureCursorVisibleHook) {
    ensureCursorVisibleHook();
  }
}

void TextEditorCore::requestAutocomplete() {
  if (requestAutocompleteHook) {
    requestAutocompleteHook();
  }
}

void TextEditorCore::fireContentUpdate() {
  if (onContentUpdateInternal) {
    onContentUpdateInternal();
  }
}

// ---------------------------------------------------------------------------
// UndoRecord
// ---------------------------------------------------------------------------

UndoRecord::UndoRecord(std::string_view added, const Coordinates& addedStart,
                       const Coordinates& addedEnd, std::string_view removed,
                       const Coordinates& removedStart, const Coordinates& removedEnd,
                       const EditorState& before, const EditorState& after)
    : added(added),
      addedStart(addedStart),
      addedEnd(addedEnd),
      removed(removed),
      removedStart(removedStart),
      removedEnd(removedEnd),
      before(before),
      after(after) {
  UTILS_RELEASE_ASSERT(addedStart <= addedEnd);
  UTILS_RELEASE_ASSERT(removedStart <= removedEnd);
}

void UndoRecord::undo(TextEditorCore* core) {
  if (!added.empty()) {
    core->deleteRange(addedStart, addedEnd);
    core->colorize(addedStart.line - 1, addedEnd.line - addedStart.line + 2);
  }

  if (!removed.empty()) {
    auto start = removedStart;
    core->insertTextAt(start, removed);
    core->colorize(removedStart.line - 1, removedEnd.line - removedStart.line + 2);
  }

  core->mutableState() = before;
}

void UndoRecord::redo(TextEditorCore* core) {
  if (!removed.empty()) {
    core->deleteRange(removedStart, removedEnd);
    core->colorize(removedStart.line - 1, removedEnd.line - removedStart.line + 1);
  }

  if (!added.empty()) {
    auto start = addedStart;
    core->insertTextAt(start, added);
    core->colorize(addedStart.line - 1, addedEnd.line - addedStart.line + 1);
  }

  core->mutableState() = after;
}

// ---------------------------------------------------------------------------
// SVG language definition
// ---------------------------------------------------------------------------

const LanguageDefinition& LanguageDefinition::SVG() {
  static const LanguageDefinition langDef = [] {
    LanguageDefinition def;

    // SVG element names - used as keywords so tag names like <rect>, <circle>
    // highlight distinctly from unknown elements. This list is hardcoded
    // rather than pulled from kSVGElementNames because the text_editor
    // target must not depend on //donner/svg. Callers that want the full
    // registry-derived list can add more via `def.keywords.insert(...)`.
    static constexpr std::array keywords{
        "a",
        "animate",
        "animateMotion",
        "animateTransform",
        "circle",
        "clipPath",
        "defs",
        "desc",
        "ellipse",
        "feBlend",
        "feColorMatrix",
        "feComponentTransfer",
        "feComposite",
        "feConvolveMatrix",
        "feDiffuseLighting",
        "feDisplacementMap",
        "feDistantLight",
        "feDropShadow",
        "feFlood",
        "feFuncA",
        "feFuncB",
        "feFuncG",
        "feFuncR",
        "feGaussianBlur",
        "feImage",
        "feMerge",
        "feMergeNode",
        "feMorphology",
        "feOffset",
        "fePointLight",
        "feSpecularLighting",
        "feSpotLight",
        "feTile",
        "feTurbulence",
        "filter",
        "g",
        "image",
        "line",
        "linearGradient",
        "marker",
        "mask",
        "mpath",
        "path",
        "pattern",
        "polygon",
        "polyline",
        "radialGradient",
        "rect",
        "set",
        "stop",
        "style",
        "svg",
        "switch",
        "symbol",
        "text",
        "textPath",
        "title",
        "tspan",
        "use",
    };
    def.keywords.insert(keywords.begin(), keywords.end());

    // Known SVG/CSS attribute names - highlighted as KnownIdentifier.
    static constexpr std::array knownAttrs{
        "id",
        "class",
        "style",
        "viewBox",
        "xmlns",
        "href",
        "transform",
        "fill",
        "stroke",
        "opacity",
        "d",
        "cx",
        "cy",
        "r",
        "rx",
        "ry",
        "x",
        "y",
        "width",
        "height",
        "x1",
        "y1",
        "x2",
        "y2",
        "preserveAspectRatio",
        "offset",
        "stop-color",
        "stop-opacity",
        "font-family",
        "font-size",
        "font-weight",
        "font-style",
        "text-anchor",
        "dominant-baseline",
        "stroke-width",
        "stroke-linecap",
        "stroke-linejoin",
        "stroke-dasharray",
        "fill-opacity",
        "stroke-opacity",
        "fill-rule",
        "clip-path",
        "clip-rule",
        "mask",
        "filter",
        "display",
        "visibility",
        "color",
        "pointer-events",
    };
    for (const auto& attr : knownAttrs) {
      def.identifiers.emplace(attr, Identifier(attr));
    }

    // Custom XML-aware tokenizer.
    def.tokenize = [](const char* inBegin, const char* inEnd, const char*& outBegin,
                      const char*& outEnd, ColorIndex& outColor) -> bool {
      if (inBegin >= inEnd) {
        return false;
      }

      const char* p = inBegin;
      const char c = *p;

      // Tag delimiters: <, </, />, >
      if (c == '<') {
        if (p + 1 < inEnd && p[1] == '/') {
          outBegin = p;
          outEnd = p + 2;
          outColor = ColorIndex::Punctuation;
          return true;
        }
        outBegin = p;
        outEnd = p + 1;
        outColor = ColorIndex::Punctuation;
        return true;
      }
      if (c == '>') {
        outBegin = p;
        outEnd = p + 1;
        outColor = ColorIndex::Punctuation;
        return true;
      }
      if (c == '/' && p + 1 < inEnd && p[1] == '>') {
        outBegin = p;
        outEnd = p + 2;
        outColor = ColorIndex::Punctuation;
        return true;
      }

      // Quoted strings (attribute values).
      if (c == '"' || c == '\'') {
        outBegin = p;
        outEnd = p + 1;
        outColor = ColorIndex::Punctuation;
        return true;
      }

      // Entity references: &name; or &#digits; or &#xhex;
      if (c == '&') {
        ++p;
        if (p < inEnd && *p == '#') {
          ++p;
          if (p < inEnd && (*p == 'x' || *p == 'X')) {
            ++p;
          }
        }
        while (p < inEnd && *p != ';' && *p != '<' && *p != '>' && *p != ' ' && *p != '\t' &&
               *p != '\n') {
          ++p;
        }
        if (p < inEnd && *p == ';') {
          ++p;
        }
        outBegin = inBegin;
        outEnd = p;
        outColor = ColorIndex::Number;
        return true;
      }

      // Numbers
      if ((c >= '0' && c <= '9') || (c == '-' && p + 1 < inEnd && p[1] >= '0' && p[1] <= '9') ||
          (c == '.' && p + 1 < inEnd && p[1] >= '0' && p[1] <= '9')) {
        if (c == '-') {
          ++p;
        }
        while (p < inEnd && ((*p >= '0' && *p <= '9') || *p == '.')) {
          ++p;
        }
        if (p < inEnd && (*p == 'e' || *p == 'E')) {
          ++p;
          if (p < inEnd && (*p == '+' || *p == '-')) {
            ++p;
          }
          while (p < inEnd && *p >= '0' && *p <= '9') {
            ++p;
          }
        }
        if (p < inEnd && *p == '%') {
          ++p;
        } else {
          const char* unitStart = p;
          while (p < inEnd && ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z'))) {
            ++p;
          }
          (void)unitStart;
        }
        outBegin = inBegin;
        outEnd = p;
        outColor = ColorIndex::Number;
        return true;
      }

      // Identifiers
      if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == ':' ||
          static_cast<unsigned char>(c) >= 0x80) {
        ++p;
        while (p < inEnd && ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
                             (*p >= '0' && *p <= '9') || *p == '_' || *p == '-' || *p == '.' ||
                             *p == ':' || static_cast<unsigned char>(*p) >= 0x80)) {
          ++p;
        }
        outBegin = inBegin;
        outEnd = p;
        outColor = ColorIndex::Identifier;
        return true;
      }

      // Equals sign (structural, not colored)
      if (c == '=') {
        outBegin = p;
        outEnd = p + 1;
        outColor = ColorIndex::Punctuation;
        return true;
      }

      return false;
    };

    def.commentStart = "<!--";
    def.commentEnd = "-->";
    def.singleLineComment = "";

    def.caseSensitive = true;
    def.autoIndentation = true;
    def.name = "SVG";

    return def;
  }();

  return langDef;
}

}  // namespace donner::editor
