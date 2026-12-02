#pragma once
/// @file

#include <algorithm>
#include <cassert>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "donner/base/RcString.h"
#include "donner/base/StringUtils.h"
#include "donner/base/Utf8.h"
#include "donner/base/Utils.h"

namespace donner::editor {

/**
 * Coordinates representing a position in the text buffer, using a grid-based
 * system where tabs are expanded to spaces according to the tab size setting.
 */
struct Coordinates {
  int line = 0;    //!< Line number (0-based)
  int column = 0;  //!< Column number (0-based, in spaces)

  Coordinates() = default;

  /**
   * Create a new coordinate pair at a given line and column.
   *
   * @param line Line number (0-based)
   * @param column Column number (0-based, in spaces)
   */
  Coordinates(int line, int column) : line(line), column(column) {
    assert(line >= 0);
    assert(line >= 0);
  }

  /**
   * Get invalid coordinates for error cases.
   */
  static Coordinates Invalid() {
    static Coordinates invalid(-1, -1);
    return invalid;
  }

  /// Equality operator.
  bool operator==(const Coordinates& other) const = default;

  /// Spaceship comparison operator.
  auto operator<=>(const Coordinates& other) const = default;
};

/**
 * Color indices for different syntax elements. Used with the editor's color
 * palette to determine how different parts of the text should be colored.
 */
enum class ColorIndex {
  Default,
  Keyword,
  Number,
  String,
  CharLiteral,
  Punctuation,
  Identifier,
  KnownIdentifier,
  Comment,
  MultiLineComment,
  Background,
  Cursor,
  Selection,
  ErrorMarker,
  Breakpoint,
  BreakpointOutline,
  CurrentLineIndicator,
  CurrentLineIndicatorOutline,
  LineNumber,
  CurrentLineFill,
  CurrentLineFillInactive,
  CurrentLineEdge,
  ErrorMessage,
  BreakpointDisabled,
  UserFunction,
  UserType,
  UniformVariable,
  GlobalVariable,
  LocalVariable,
  FunctionArgument,
  CssAtRule,
  CssSelector,
  CssCustomProperty,
  CssFunction,
  CssColor,
  Max
};

/**
 * A single character in the text buffer with associated syntax highlighting
 * information.
 */
struct Glyph {
  char character;                               //!< The actual character
  ColorIndex colorIndex = ColorIndex::Default;  //!< Color to use for this character
  bool isComment : 1;                           //!< Part of a single-line comment
  bool isMultiLineComment : 1;                  //!< Part of a multi-line comment

  bool hasCssColor : 1 =
      false;  //!< Cached CSS token color takes precedence over the XML line pass.
  unsigned char cssRegionKind : 2 = 0;  //!< Previously painted CSS grammar, or zero for XML.

  std::uint8_t svgMarkupColor = 0;  //!< XML token role, or Default for dictionary-based coloring.

  /// Create a character with its syntax-color index.
  /// @param c Character stored in the glyph.
  /// @param color Syntax-color index.
  Glyph(char c, ColorIndex color)
      : character(c), colorIndex(color), isComment(false), isMultiLineComment(false) {}
};

/**
 * A single line of text, stored as a vector of glyphs.
 * This inherits from std::vector<Glyph> purely for convenience.
 */
struct Line : public std::vector<Glyph> {
  /// Glyph storage underlying a line of text.
  using Base = std::vector<Glyph>;

  /// Insert a colored character before the supplied iterator.
  /// @param it Insertion position in the line.
  /// @param ch Character to insert.
  /// @param color Syntax-color index.
  void emplace(iterator it, char ch, ColorIndex color) { Base::insert(it, Glyph(ch, color)); }
};

namespace details {

// Counts leading whitespace (in character positions, tabs counted as tabSize)
inline int CountLeadingWhitespace(const Line& line, int tabSize) {
  int indent = 0;
  for (const auto& glyph : line) {
    if (glyph.character == ' ') {
      indent++;
    } else if (glyph.character == '\t') {
      indent += tabSize;
    } else {
      break;
    }
  }
  return indent;
}

}  // namespace details

/**
 * Manages a collection of lines (the raw text) plus related text operations
 * like insert, delete, and substring extraction.
 */
class TextBuffer {
public:
  /// Ordered line storage for the text buffer.
  using Lines = std::vector<Line>;

  /**
   * Create an empty text buffer.
   */
  TextBuffer() {
    lines_.emplace_back();  // Always keep at least one line
  }

  /**
   * Replace the entire buffer with new text.
   *
   * @param text The new text to load into the buffer.
   */
  void setText(std::string_view text) {
    // Clear existing state

    lines_.clear();

    // Split on newline and create lines
    size_t start = 0;
    while (start < text.size()) {
      const auto newlinePos = text.find_first_of('\n', start);
      if (newlinePos == std::string_view::npos) {
        lines_.push_back(makeLine(text.substr(start)));
        break;
      } else {
        lines_.push_back(makeLine(text.substr(start, newlinePos - start)));
        start = newlinePos + 1;  // skip the '\n'
      }
    }

    if (lines_.empty()) {
      lines_.emplace_back();  // Always keep at least one line
    }
    invalidateLineOffsets(/*clearBorrowed=*/true);
  }

  /**
   * Get the entire text buffer as a single string, joined by newlines.
   */
  std::string getText() const {
    std::string result;
    result.reserve(estimatedSize());
    for (size_t i = 0; i < lines_.size(); i++) {
      for (auto& g : lines_[i]) {
        result.push_back(g.character);
      }
      if (i + 1 < lines_.size()) {
        result.push_back('\n');
      }
    }
    return result;
  }

  /// Tab stop width in columns used by TextBuffer column/index conversions.
  int tabSize() const { return tabSize_; }

  /// Byte count of the joined text without constructing a copy of it.
  std::size_t byteLength() const {
    if (lines_.empty()) {
      return 0u;
    }
    ensureLineOffsets();
    return lineByteOffsets_.back() + lines_.back().size();
  }

  /**
   * Get the text in [start, end), inclusive of start and exclusive of end. Columns are visual
   * columns, as everywhere else in this buffer, so they are converted to glyph indices before the
   * glyphs are read.
   */
  std::string getText(const Coordinates& start, const Coordinates& end) const {
    if (!isValidCoord(start) || !isValidCoord(end, /*exclusiveEnd=*/true)) {
      return {};
    }
    if (start == end) {
      return {};
    }

    const int startIndex = getCharacterIndex(start);
    const int endIndex = getCharacterIndex(end);

    std::string result;
    // If start.line == end.line, just grab the substring
    if (start.line == end.line) {
      auto& line = lines_[start.line];
      const int beginIndex = std::min(startIndex, endIndex);
      const int stopIndex = std::max(startIndex, endIndex);
      for (int c = beginIndex; c < stopIndex && c < (int)line.size(); ++c) {
        result.push_back(line[c].character);
      }
      return result;
    }
    // Otherwise, grab partial from the first line
    {
      auto& line = lines_[start.line];
      for (int c = startIndex; c < (int)line.size(); ++c) {
        result.push_back(line[c].character);
      }
    }
    // Middle lines
    for (int l = start.line + 1; l < end.line; ++l) {
      auto& line = lines_[l];
      result.push_back('\n');
      for (auto& g : line) {
        result.push_back(g.character);
      }
    }
    // Last line partial
    if (start.line < end.line && end.line < (int)lines_.size()) {
      result.push_back('\n');
      auto& line = lines_[end.line];
      for (int c = 0; c < endIndex && c < (int)line.size(); ++c) {
        result.push_back(line[c].character);
      }
    }
    return result;
  }

  /**
   * Get the text in a given line.
   *
   * @param line The line number to get.
   */
  const Line& getLineGlyphs(int line) const UTILS_LIFETIME_BOUND {
    UTILS_RELEASE_ASSERT(line >= 0 && line < static_cast<int>(lines_.size()));

    return lines_[line];
  }

  /**
   * Get a fixed-length mutable view of the glyphs on \p line for in-place attribute updates
   * (such as syntax-highlighting color or comment flags) that cannot change line byte length.
   *
   * @param line The line number to get.
   */
  std::span<Glyph> getLineGlyphsSpanMutable(int line) UTILS_LIFETIME_BOUND {
    UTILS_RELEASE_ASSERT(line >= 0 && line < static_cast<int>(lines_.size()));

    return lines_[line];
  }

  /**
   * Mutate \p line in place through \p fn without retaining a borrow on the line reference.
   * Invalidates the cached line byte offsets after \p fn completes.
   *
   * @param line The line number to mutate.
   * @param fn Callable invoked with `Line&` for \p line.
   */
  template <typename Fn>
  void mutateLine(int line, Fn&& fn) {
    UTILS_RELEASE_ASSERT(line >= 0 && line < static_cast<int>(lines_.size()));
    std::forward<Fn>(fn)(lines_[line]);
    invalidateLineOffsets();
  }

  /**
   * Get the text in a given line.
   *
   * @param line The line number to get.
   */
  Line& getLineGlyphsMutable(int line) UTILS_LIFETIME_BOUND {
    UTILS_RELEASE_ASSERT(line >= 0 && line < static_cast<int>(lines_.size()));
    trackBorrowedLine(line);

    return lines_[line];
  }

  /**
   * Insert text at a given position. Splits lines, handles newlines, etc.
   *
   * @param where Coordinates where the text should be inserted.
   * @param text The text to insert (can include newlines).
   * @param indent Whether to apply special indentation logic if desired.
   * @return The number of lines inserted (not counting the original partial line).
   */
  int insertTextAt(Coordinates& /* inout */ where, std::string_view text, bool indent = false) {
    UTILS_RELEASE_ASSERT(!lines_.empty());
    invalidateLineOffsets();

    // Calculate initial indentation
    int autoIndentStart =
        indent ? details::CountLeadingWhitespace(lines_[where.line], tabSize_) : 0;
    int charIndex = getCharacterIndex(where);
    int totalLines = 0;
    int autoIndent = autoIndentStart;

    for (size_t i = 0; i < text.length(); ++i) {
      UTILS_RELEASE_ASSERT(!lines_.empty());

      if (text[i] == '\r') {
        continue;
      }

      if (text[i] == '\n') {
        insertLineAfterSplit(where.line, charIndex);
        ++where.line;
        charIndex = 0;
        where.column = 0;
        ++totalLines;

        if (indent) {
          // Check if the next line is already indented
          bool lineIsAlreadyIndented =
              (i + 1 < text.length() && StringUtils::IsAsciiWhitespace(text[i + 1]) &&
               text[i + 1] != '\n' && text[i + 1] != '\r');

          // Check for unindent on closing brace
          auto nextNonSpace = text.find_first_not_of(" \t", i + 1);
          if (nextNonSpace != std::string_view::npos && text[nextNonSpace] == '}') {
            autoIndent = std::max(0, autoIndent - tabSize_);
          }

          int actualAutoIndent = autoIndent;
          if (lineIsAlreadyIndented) {
            actualAutoIndent = autoIndentStart;

            size_t pos = i + 1;
            while (pos < text.length() && StringUtils::IsAsciiWhitespace(text[pos]) &&
                   text[pos] != '\n' && text[pos] != '\r') {
              actualAutoIndent = std::max(0, actualAutoIndent - tabSize_);
              pos++;
            }
          }

          // Calculate indentation characters
          int tabCount = actualAutoIndent / tabSize_;
          int spaceCount = actualAutoIndent - tabCount * tabSize_;
          if (expandTabsToSpaces_) {
            tabCount = 0;
            spaceCount = actualAutoIndent;
          }

          charIndex = tabCount + spaceCount;
          where.column = actualAutoIndent;

          // Insert indentation characters
          while (spaceCount-- > 0) {
            lines_[where.line].insert(lines_[where.line].begin(), Glyph(' ', ColorIndex::Default));
          }
          while (tabCount-- > 0) {
            lines_[where.line].insert(lines_[where.line].begin(), Glyph('\t', ColorIndex::Default));
          }
        }
      } else {
        char currentChar = text[i];
        bool isTab = (currentChar == '\t');
        auto& line = lines_[where.line];
        int charLen = glyphByteLength(text, static_cast<int>(i));

        if (charIndex > (int)line.size()) {
          charIndex = (int)line.size();
        }

        while (charLen-- > 0 && i < text.length()) {
          line.insert(line.begin() + charIndex++, Glyph(text[i++], ColorIndex::Default));
        }
        --i;  // Adjust for outer loop increment

        where.column += (isTab ? tabSize_ : 1);
      }
    }

    return totalLines;
  }

  /**
   * Remove text in [start, end). Merges lines if needed.
   *
   * Example:
   * ```
   * Line0
   * Line1
   * Line2
   * ```
   *
   * If you remove 'Line0' entirely, you'd pass start.column=0 and end.column=5.
   * If you want to remove multi-line, for example removing `0Lin`, pass
   * start (0,4) and end (1,3).
   *
   * @param start The start of the range to remove (inclusive).
   * @param end The end of the range to remove (exclusive).
   */
  void deleteRange(const Coordinates& start, const Coordinates& end) {
    UTILS_RELEASE_ASSERT(isValidCoord(start));
    UTILS_RELEASE_ASSERT(isValidCoord(end, /*exclusiveEnd=*/true));
    UTILS_RELEASE_ASSERT(end >= start);

    if (start == end) {
      return;
    }

    Coordinates actualEnd = end;
    if (end.column == getLineMaxColumn(end.line) + 1) {
      // One past the end includes the line's newline. The last line has none, so stop at its end.
      if (end.line + 1 < static_cast<int>(lines_.size())) {
        actualEnd.line++;
        actualEnd.column = 0;
      } else {
        actualEnd.column = getLineMaxColumn(end.line);
      }
    }

    const int startIndex = getCharacterIndex(start);
    const int endIndex = getCharacterIndex(actualEnd);

    // If single-line
    if (start.line == actualEnd.line) {
      Line& line = lines_[start.line];
      line.erase(line.begin() + startIndex, line.begin() + endIndex);

    } else {
      // Delete across multiple lines
      Line& firstLine = lines_[start.line];
      // Handle first partial line
      firstLine.erase(firstLine.begin() + startIndex, firstLine.end());

      if (actualEnd.line < lines_.size() && !lines_[actualEnd.line].empty()) {
        Line& lastLine = lines_[actualEnd.line];

        lastLine.erase(lastLine.begin(), lastLine.begin() + endIndex);
        // Merge first and last line
        firstLine.insert(firstLine.end(), lastLine.begin(), lastLine.end());
      }

      // Remove everything between
      removeLine(start.line + 1, actualEnd.line + 1);
    }
    invalidateLineOffsets();
  }

  /**
   * Insert an empty line at index, or optionally split at a column in an
   * existing line. Returns a reference to the newly inserted line.
   */
  Line& insertLine(int index, int column = 0) UTILS_LIFETIME_BOUND {
    invalidateLineOffsets(/*clearBorrowed=*/true);
    if (index < 0) {
      index = 0;
    }
    if (index > (int)lines_.size()) {
      index = (int)lines_.size();
    }
    if (column > 0 && index < (int)lines_.size()) {
      // Split existing line at column
      auto& oldLine = lines_[index];
      if (column > (int)oldLine.size()) {
        column = (int)oldLine.size();
      }
      Line newLine;
      newLine.insert(newLine.end(), oldLine.begin() + column, oldLine.end());
      oldLine.erase(oldLine.begin() + column, oldLine.end());
      lines_.insert(lines_.begin() + index + 1, std::move(newLine));
      trackBorrowedLine(index + 1);
      return lines_[index + 1];
    } else {
      // Insert a fresh blank line
      Line blankLine;
      lines_.insert(lines_.begin() + index, blankLine);
      trackBorrowedLine(index);
      return lines_[index];
    }
  }

  /**
   * Remove a single line at the given index if valid.
   */
  void removeLine(int index) {
    if (index < 0 || index >= (int)lines_.size()) {
      return;
    }
    lines_.erase(lines_.begin() + index);
    std::erase_if(borrowedMutableLines_, [index](int idx) { return idx >= index; });
    if (lines_.empty()) {
      lines_.emplace_back();
    }
    invalidateLineOffsets();
  }

  /**
   * Remove lines in the range [start, end).
   */
  void removeLine(int start, int end) {
    if (start < 0) {
      start = 0;
    }
    if (end > (int)lines_.size()) {
      end = (int)lines_.size();
    }
    if (start >= end) {
      return;
    }
    lines_.erase(lines_.begin() + start, lines_.begin() + end);
    std::erase_if(borrowedMutableLines_, [start](int idx) { return idx >= start; });
    if (lines_.empty()) {
      lines_.emplace_back();
    }
    invalidateLineOffsets();
  }

  /**
   * Query the max column index of a given line (i.e. length of that line).
   */
  int getLineMaxColumn(int line) const {
    if (line >= static_cast<int>(lines_.size())) {
      return 0;
    }

    const auto& lineContent = lines_[line];
    int col = 0;
    for (int i = 0; i < static_cast<int>(lineContent.size());) {
      char c = lineContent[i].character;
      if (c == '\t') {
        col = (col / tabSize_) * tabSize_ + tabSize_;
      } else {
        col++;
      }
      i += glyphByteLength(lineContent, i);
    }

    return col;
  }

  /// Returns true when \p c is a UTF-8 continuation byte (`10xxxxxx`).
  static bool isUtf8Continuation(char c) { return (static_cast<unsigned char>(c) & 0xC0) == 0x80; }

  /**
   * Byte length of the glyph starting at \p index in \p line: counts the lead byte plus only the
   * actual UTF-8 continuation bytes immediately following it (up to the nominal sequence length),
   * or 1 for ASCII, stray continuation bytes, or invalid lead bytes.
   *
   * @param line Line buffer.
   * @param index Byte index within \p line.
   */
  static int glyphByteLength(std::span<const Glyph> line, int index) {
    if (index < 0 || index >= static_cast<int>(line.size())) {
      return 1;
    }
    const int nominal = Utf8::SequenceLength(line[index].character);
    if (nominal <= 1) {
      return 1;
    }
    int length = 1;
    const int limit = std::min(static_cast<int>(line.size()), index + nominal);
    while (index + length < limit && isUtf8Continuation(line[index + length].character)) {
      ++length;
    }
    return length;
  }

  /**
   * Byte length of the glyph starting at \p index in \p text, counting only actual continuation
   * bytes present up to the nominal UTF-8 sequence length.
   *
   * @param text UTF-8 byte sequence.
   * @param index Byte index within \p text.
   */
  static int glyphByteLength(std::string_view text, int index) {
    if (index < 0 || index >= static_cast<int>(text.size())) {
      return 1;
    }
    const int nominal = Utf8::SequenceLength(text[index]);
    if (nominal <= 1) {
      return 1;
    }
    int length = 1;
    const int limit = std::min(static_cast<int>(text.size()), index + nominal);
    while (index + length < limit && isUtf8Continuation(text[index + length])) {
      ++length;
    }
    return length;
  }

  /**
   * Query how many characters (glyphs) are on a given line.
   */
  int getLineCharacterCount(int line) const {
    if (line >= static_cast<int>(lines_.size())) {
      return 0;
    }

    const auto& lineContent = lines_[line];
    int count = 0;
    for (int i = 0; i < static_cast<int>(lineContent.size()); count++) {
      i += glyphByteLength(lineContent, i);
    }

    return count;
  }

  /**
   * Convert (line, column) to the internal character index within its line.
   */
  int getCharacterIndex(const Coordinates& coords) const {
    // TODO: Debug issues with coordinate conversion
    // UTILS_RELEASE_ASSERT(isValidCoord(coords, /*exclusiveEnd=*/true));

    const auto& line = lines_[coords.line];
    int col = 0;
    int index = 0;

    while (index < static_cast<int>(line.size()) && col < coords.column) {
      if (line[index].character == '\t') {
        col = (col / tabSize_) * tabSize_ + tabSize_;
      } else {
        ++col;
      }
      index += glyphByteLength(line, index);
    }

    // A truncated UTF-8 sequence at the end of the line must not step past the last glyph.
    return std::min(index, static_cast<int>(line.size()));
  }

  /// Progress through a line when mapping nondecreasing UTF-8 byte indices.
  struct LineColumnCursor {
    int nextByte = 0;  ///< Byte position after the last decoded glyph.
    int column = 0;    ///< Corresponding editor column, including tab expansion.
  };

  /// Resolve a byte index using a cursor for this line. Reset the cursor when changing lines.
  /// @param line Zero-based line index.
  /// @param index UTF-8 byte index, nondecreasing between calls using the same cursor.
  /// @param cursor Current byte and column position, advanced by this call.
  /// @return Editor column at the requested byte index.
  int getCharacterColumn(int line, int index, LineColumnCursor& cursor) const {
    if (line < 0 || line >= static_cast<int>(lines_.size())) {
      return 0;
    }
    const auto& content = lines_[line];
    const int limit = std::min(index, static_cast<int>(content.size()));
    while (cursor.nextByte < limit) {
      const char c = content[cursor.nextByte].character;
      cursor.nextByte += glyphByteLength(content, cursor.nextByte);
      cursor.column = c == '\t' ? (cursor.column / tabSize_ + 1) * tabSize_ : cursor.column + 1;
    }
    return cursor.column;
  }

  /// Resolve a single byte index to its editor column.
  int getCharacterColumn(int line, int index) const {
    LineColumnCursor cursor;
    return getCharacterColumn(line, index, cursor);
  }

  /**
   * Resolve a coordinate to a byte offset in the full buffer text.
   *
   * @param coords Coordinate to resolve.
   */
  std::size_t getByteOffset(const Coordinates& coords) const {
    if (lines_.empty()) {
      return 0;
    }

    ensureLineOffsets();
    if (coords.line >= static_cast<int>(lines_.size())) {
      return lineByteOffsets_.back() + lines_.back().size();
    }

    const int lineNumber = std::max(0, coords.line);
    const std::size_t offset = lineByteOffsets_[lineNumber];
    const int charIndex = getCharacterIndex(Coordinates(lineNumber, std::max(0, coords.column)));
    return offset +
           std::min<std::size_t>(static_cast<std::size_t>(charIndex), lines_[lineNumber].size());
  }

  /**
   * Resolve a full-buffer byte offset to editor coordinates.
   *
   * Offsets are interpreted against \ref getText(), where line breaks are represented by single
   * `\n` bytes between lines. Offsets that point at a line break resolve to the end of the
   * preceding line; offsets after a line break resolve to the start of the next line.
   *
   * @param offset Byte offset in the full buffer text.
   */
  Coordinates getCoordinatesAtByteOffset(std::size_t offset) const {
    if (lines_.empty()) {
      return Coordinates(0, 0);
    }

    ensureLineOffsets();
    const auto it = std::upper_bound(lineByteOffsets_.begin(), lineByteOffsets_.end(), offset);
    const int line =
        it == lineByteOffsets_.begin() ? 0 : static_cast<int>((it - lineByteOffsets_.begin()) - 1);
    const std::size_t remaining = offset - lineByteOffsets_[line];
    if (remaining <= lines_[line].size()) {
      return Coordinates(line, getCharacterColumn(line, static_cast<int>(remaining)));
    }
    return Coordinates(line, getLineMaxColumn(line));
  }

  /**
   * The total number of lines in the buffer.
   */
  int getTotalLines() const { return (int)lines_.size(); }

private:
  /// Text split into lines.
  Lines lines_;

  /// Cached starting byte offset of each line in the joined buffer text.
  mutable std::vector<std::size_t> lineByteOffsets_;

  /// Cached total byte length of the joined buffer text matching \ref lineByteOffsets_.
  mutable std::size_t cachedTotalBytes_ = 0;

  /// True when \ref lineByteOffsets_ must be recomputed before use.
  mutable bool lineByteOffsetsDirty_ = true;

  /// Line indices whose mutable references were handed out since the last line-table reset.
  mutable std::unordered_set<int> borrowedMutableLines_;

  /// Number of spaces per tab character.
  int tabSize_ = 2;

  /// Whether or not tabs are converted to spaces on insert.
  // TODO: Make this settable from the public API.
  bool expandTabsToSpaces_ = true;

  void invalidateLineOffsets(bool clearBorrowed = false) {
    lineByteOffsetsDirty_ = true;
    if (clearBorrowed) {
      borrowedMutableLines_.clear();
    }
  }

  void trackBorrowedLine(int line) {
    lineByteOffsetsDirty_ = true;
    borrowedMutableLines_.insert(line);
  }

  bool borrowedLinesMatchCache() const {
    for (const int idx : borrowedMutableLines_) {
      if (idx < 0 || static_cast<std::size_t>(idx) >= lines_.size()) {
        return false;
      }
      const std::size_t cachedLen = static_cast<std::size_t>(idx) + 1 < lines_.size()
                                        ? (lineByteOffsets_[idx + 1] - lineByteOffsets_[idx] - 1)
                                        : (cachedTotalBytes_ - lineByteOffsets_[idx]);
      if (lines_[idx].size() != cachedLen) {
        return false;
      }
    }
    return true;
  }

  void ensureLineOffsets() const {
    if (!lineByteOffsetsDirty_ && borrowedLinesMatchCache()) {
      return;
    }
    const std::size_t lineCount = lines_.size();
    std::erase_if(borrowedMutableLines_, [lineCount](int idx) {
      return idx < 0 || static_cast<std::size_t>(idx) >= lineCount;
    });
    lineByteOffsets_.resize(lineCount);
    std::size_t offset = 0;
    for (std::size_t i = 0; i < lineCount; ++i) {
      lineByteOffsets_[i] = offset;
      offset += lines_[i].size() + 1;
    }
    cachedTotalBytes_ = lineCount == 0 ? 0 : offset - 1;
    lineByteOffsetsDirty_ = false;
  }

  /**
   * Helper: turn a string_view into a Line of Glyphs.
   */
  static Line makeLine(std::string_view text) {
    Line line;
    line.reserve(text.size());
    for (char c : text) {
      line.emplace_back(c, ColorIndex::Default);
    }
    return line;
  }

  Line& insertLineAfterSplit(int index, int charIndex) {
    invalidateLineOffsets();
    if (index < 0) {
      index = 0;
    }
    if (index >= static_cast<int>(lines_.size())) {
      lines_.emplace_back();
      return lines_.back();
    }

    Line& oldLine = lines_[index];
    charIndex = std::clamp(charIndex, 0, static_cast<int>(oldLine.size()));
    Line newLine;
    newLine.insert(newLine.end(), oldLine.begin() + charIndex, oldLine.end());
    oldLine.erase(oldLine.begin() + charIndex, oldLine.end());
    lines_.insert(lines_.begin() + index + 1, std::move(newLine));
    return lines_[index + 1];
  }

  /**
   * Helper: estimate final size of getText() so we can reserve().
   */
  size_t estimatedSize() const {
    size_t result = 0;
    for (auto& l : lines_) {
      result += l.size() + 1;  // plus a newline
    }
    return result;
  }

  /**
   * Check if a coordinate is valid. Columns are visual columns, so the bound is the line's
   * tab-expanded width from \ref getLineMaxColumn, not its glyph count.
   *
   * @param coord The coordinate to check.
   * @param exclusiveEnd If true, the coordinate is considered valid if it is one past the end, to
   * match iterator semantics where \c end() is not included.
   */
  bool isValidCoord(const Coordinates& coord, bool exclusiveEnd = false) const {
    if (coord.line >= 0 && coord.line < (int)lines_.size()) {
      const int maxColumn = getLineMaxColumn(coord.line);
      if (coord.column >= 0 && coord.column <= maxColumn) {
        return true;
      } else if (exclusiveEnd && coord.column == maxColumn + 1) {
        return true;
      }
    }

    return false;
  }

  /**
   * Insert a substring (no newlines) directly into the current line at the
   * given coordinate, shifting glyphs to the right.
   */
  void insertSubstr(Coordinates& where, std::string_view text, bool /*indent*/) {
    invalidateLineOffsets();
    auto& line = lines_[where.line];
    // Bound the column
    where.column = std::min(where.column, (int)line.size());
    // Insert each character
    for (char c : text) {
      line.emplace(line.begin() + where.column, c, ColorIndex::Default);
      where.column++;
    }
  }

  /**
   * Insert a newline at the given coordinate (splits the line).
   */
  void newLine(Coordinates& where) {
    invalidateLineOffsets();
    auto& oldLine = lines_[where.line];
    // Everything after 'where.column' goes to the new line
    Line newLine;
    newLine.insert(newLine.end(), oldLine.begin() + where.column, oldLine.end());
    oldLine.erase(oldLine.begin() + where.column, oldLine.end());

    // Insert the new line after the current one
    lines_.insert(lines_.begin() + where.line + 1, std::move(newLine));
    where.line++;
    where.column = 0;
  }
};

}  // namespace donner::editor
