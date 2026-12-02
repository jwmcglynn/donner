#include "donner/editor/SoftWrap.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

namespace donner::editor {
namespace {

bool IsUtf8Continuation(char ch) {
  return (static_cast<std::uint8_t>(ch) & 0xC0) == 0x80;
}

int NominalUtf8Length(char lead) {
  const std::uint8_t byte = static_cast<std::uint8_t>(lead);
  if (byte < 0x80) {
    return 1;
  }
  if ((byte & 0xE0) == 0xC0) {
    return 2;
  }
  if ((byte & 0xF0) == 0xE0) {
    return 3;
  }
  if ((byte & 0xF8) == 0xF0) {
    return 4;
  }
  return 1;
}

std::size_t Utf8GlyphByteLength(std::string_view line, std::size_t index) {
  const int nominal = NominalUtf8Length(line[index]);
  std::size_t len = 1;
  const std::size_t limit = std::min(line.size(), index + static_cast<std::size_t>(nominal));
  while (index + len < limit && IsUtf8Continuation(line[index + len])) {
    ++len;
  }
  return len;
}

int AdvanceColumn(int column, char ch, int effectiveTabSize) {
  return ch == '\t' ? (column / effectiveTabSize + 1) * effectiveTabSize : column + 1;
}

int LeadingWhitespaceColumns(std::string_view line, int tabSize) {
  const int effectiveTabSize = std::max(1, tabSize);
  int result = 0;
  for (char ch : line) {
    if (ch == ' ' || ch == '\t') {
      result = AdvanceColumn(result, ch, effectiveTabSize);
    } else {
      break;
    }
  }
  return result;
}

bool IsSpace(char ch) {
  return ch == ' ' || ch == '\t';
}

struct GlyphSpan {
  int startColumn = 0;
  int endColumn = 0;
  bool isSpace = false;
};

std::vector<GlyphSpan> BuildGlyphSpans(std::string_view line, int tabSize) {
  const int effectiveTabSize = std::max(1, tabSize);
  std::vector<GlyphSpan> spans;
  int column = 0;
  for (std::size_t index = 0; index < line.size();) {
    const char ch = line[index];
    const std::size_t byteLen = Utf8GlyphByteLength(line, index);
    const int nextColumn =
        ch == '\t' ? (column / effectiveTabSize + 1) * effectiveTabSize : column + 1;
    spans.push_back(GlyphSpan{
        .startColumn = column,
        .endColumn = nextColumn,
        .isSpace = IsSpace(ch),
    });
    column = nextColumn;
    index += byteLen;
  }
  return spans;
}

std::size_t FindBreakBefore(const std::vector<GlyphSpan>& spans, std::size_t startGlyph,
                            std::size_t endGlyph) {
  for (std::size_t i = endGlyph; i > startGlyph; --i) {
    if (spans[i - 1].isSpace) {
      return i - 1;
    }
  }
  return endGlyph;
}

std::size_t SkipSpaces(std::string_view line, std::size_t index) {
  while (index < line.size() && IsSpace(line[index])) {
    ++index;
  }
  return index;
}

bool IsSpecialXmlPrefix(char ch) {
  return ch == '/' || ch == '!' || ch == '?';
}

bool IsXmlTagNameStop(char ch) {
  return IsSpace(ch) || ch == '>' || ch == '/';
}

std::size_t FindSegmentEnd(const std::vector<GlyphSpan>& spans, std::size_t startGlyph,
                           int targetEndColumn) {
  std::size_t fitEnd = startGlyph;
  while (fitEnd < spans.size() && spans[fitEnd].endColumn <= targetEndColumn) {
    ++fitEnd;
  }
  if (fitEnd == startGlyph) {
    fitEnd = startGlyph + 1;
  }
  if (fitEnd >= spans.size()) {
    return fitEnd;
  }
  const std::size_t breakGlyph = FindBreakBefore(spans, startGlyph, fitEnd);
  return breakGlyph > startGlyph ? breakGlyph : fitEnd;
}

std::size_t SkipLeadingSpaces(const std::vector<GlyphSpan>& spans, std::size_t index) {
  while (index < spans.size() && spans[index].isSpace) {
    ++index;
  }
  return index;
}

}  // namespace

int ComputeXmlContinuationIndent(std::string_view line, int tabSize) {
  const int effectiveTabSize = std::max(1, tabSize);
  const int leading = LeadingWhitespaceColumns(line, effectiveTabSize);
  std::size_t index = SkipSpaces(line, 0);
  if (index >= line.size() || line[index] != '<') {
    return leading;
  }

  ++index;
  int column = leading + 1;
  if (index < line.size() && IsSpecialXmlPrefix(line[index])) {
    return leading;
  }

  const int tagStartColumn = column;
  while (index < line.size() && !IsXmlTagNameStop(line[index])) {
    index += Utf8GlyphByteLength(line, index);
    ++column;
  }
  while (index < line.size() && IsSpace(line[index])) {
    column = AdvanceColumn(column, line[index], effectiveTabSize);
    ++index;
  }

  return column > tagStartColumn ? column : leading;
}

std::vector<SoftWrapSegment> ComputeSoftWrapSegments(std::string_view line, int maxColumns,
                                                     int tabSize) {
  if (line.empty()) {
    return {SoftWrapSegment{}};
  }

  const std::vector<GlyphSpan> spans = BuildGlyphSpans(line, tabSize);
  maxColumns = std::max(maxColumns, 12);
  const int continuationIndent =
      std::min(ComputeXmlContinuationIndent(line, tabSize), std::max(0, maxColumns - 8));

  std::vector<SoftWrapSegment> result;
  std::size_t startGlyph = 0;
  while (startGlyph < spans.size()) {
    const bool continuation = !result.empty();
    const int indent = continuation ? continuationIndent : 0;
    const int availableColumns = std::max(8, maxColumns - indent);
    const int startColumn = spans[startGlyph].startColumn;
    const std::size_t endGlyph = FindSegmentEnd(spans, startGlyph, startColumn + availableColumns);
    const std::size_t nextStart = SkipLeadingSpaces(spans, endGlyph);

    const int endColumn = endGlyph > startGlyph ? spans[endGlyph - 1].endColumn : startColumn;
    result.push_back(SoftWrapSegment{
        .startColumn = startColumn,
        .endColumn = endColumn,
        .indentColumns = indent,
        .continuation = continuation,
    });
    startGlyph = nextStart > startGlyph ? nextStart : endGlyph;
  }

  return result;
}

}  // namespace donner::editor
