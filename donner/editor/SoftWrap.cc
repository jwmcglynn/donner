#include "donner/editor/SoftWrap.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

#include "donner/base/xml/XMLTokenizer.h"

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

bool IsAllLeadingSpace(std::string_view text) {
  return std::all_of(text.begin(), text.end(), IsSpace);
}

int VisualColumnAtByteOffset(std::string_view line, std::size_t targetOffset,
                             int effectiveTabSize) {
  const std::size_t limit = std::min(line.size(), targetOffset);
  int column = 0;
  for (std::size_t index = 0; index < limit;) {
    column = AdvanceColumn(column, line[index], effectiveTabSize);
    index += Utf8GlyphByteLength(line, index);
  }
  return column;
}

std::optional<std::size_t> FindXmlContinuationByteOffset(std::string_view line) {
  enum class State { Initial, SawTagOpen, SawTagName, Done };
  State state = State::Initial;
  std::optional<std::size_t> targetOffset;
  xml::Tokenize(line, [&](xml::XMLToken token) {
    if (state == State::Done || !token.range.end.offset.has_value()) {
      return;
    }
    if (state == State::Initial) {
      if (token.type == xml::XMLTokenType::TextContent && IsAllLeadingSpace(token.text(line))) {
        return;
      }
      state = (token.type == xml::XMLTokenType::TagOpen && token.text(line) == "<")
                  ? State::SawTagOpen
                  : State::Done;
      return;
    }
    if (state == State::SawTagOpen) {
      if (token.type == xml::XMLTokenType::TagName) {
        targetOffset = token.range.end.offset.value();
        state = State::SawTagName;
      } else {
        state = State::Done;
      }
      return;
    }
    if (token.type == xml::XMLTokenType::Whitespace) {
      targetOffset = token.range.end.offset.value();
    }
    state = State::Done;
  });
  return targetOffset;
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
  const std::optional<std::size_t> targetOffset = FindXmlContinuationByteOffset(line);
  if (!targetOffset.has_value()) {
    return leading;
  }
  return VisualColumnAtByteOffset(line, *targetOffset, effectiveTabSize);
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
