#include "donner/editor/SessionUiShapes.h"

#include <stb/stb_truetype.h>

#include <algorithm>
#include <cmath>
#include <format>
#include <span>

namespace donner::editor {
namespace {

std::string Color(ImU32 c) {
  return std::format("#{:02x}{:02x}{:02x}{:02x}", (c >> IM_COL32_R_SHIFT) & 255,
                     (c >> IM_COL32_G_SHIFT) & 255, (c >> IM_COL32_B_SHIFT) & 255,
                     (c >> IM_COL32_A_SHIFT) & 255);
}

std::string GlyphPath(const stbtt_fontinfo& info, int index) {
  stbtt_vertex* vertices = nullptr;
  const int count = stbtt_GetGlyphShape(&info, index, &vertices);
  std::string path;
  for (int i = 0; i < count; ++i) {
    const auto& v = vertices[i];
    switch (v.type) {
      case STBTT_vmove: path += std::format("M{} {}", v.x, -v.y); break;
      case STBTT_vline: path += std::format("L{} {}", v.x, -v.y); break;
      case STBTT_vcurve: path += std::format("Q{} {} {} {}", v.cx, -v.cy, v.x, -v.y); break;
      case STBTT_vcubic:
        path += std::format("C{} {} {} {} {} {}", v.cx, -v.cy, v.cx1, -v.cy1, v.x, -v.y);
        break;
    }
  }
  stbtt_FreeShape(&info, vertices);
  return path;
}

std::string DrawGlyph(const ImFont& font, const ImFontGlyph& glyph, const ImDrawVert& a,
                      const ImDrawVert& c) {
  for (int i = 0; i < font.ConfigDataCount; ++i) {
    const ImFontConfig& cfg = font.ConfigData[i];
    const auto* data = static_cast<const unsigned char*>(cfg.FontData);
    stbtt_fontinfo info{};
    if (!data || !stbtt_InitFont(&info, data, stbtt_GetFontOffsetForIndex(data, cfg.FontNo))) {
      continue;
    }
    const int index = stbtt_FindGlyphIndex(&info, glyph.Codepoint);
    if (!index) {
      continue;
    }
    const float scale = (c.pos.x - a.pos.x) / (glyph.X1 - glyph.X0);
    const float fontScale = scale * stbtt_ScaleForPixelHeight(&info, cfg.SizePixels);
    return std::format("<path fill=\"{}\" transform=\"translate({} {}) scale({})\" d=\"{}\"/>",
                       Color(a.col), a.pos.x - scale * glyph.X0,
                       a.pos.y + scale * (std::round(font.Ascent) - glyph.Y0), fontScale,
                       GlyphPath(info, index));
  }
  return {};
}

std::string AtlasQuad(const ImDrawVert& a, const ImDrawVert& c) {
  for (const auto* font : ImGui::GetIO().Fonts->Fonts) {
    for (const auto& g : font->Glyphs) {
      if (g.U0 == a.uv.x && g.V0 == a.uv.y && g.U1 == c.uv.x && g.V1 == c.uv.y) {
        return DrawGlyph(*font, g, a, c);
      }
    }
  }
  return {};
}

struct DrawSlice {
  const ImDrawList& list;
  const ImDrawCmd& cmd;
  const Box2d clip;
  const std::map<ImTextureID, std::string>& icons;

  const ImDrawVert& vertex(unsigned index) const {
    return list.VtxBuffer[cmd.VtxOffset + list.IdxBuffer[index]];
  }
  bool visible(const ImVec2& a, const ImVec2& b, const ImVec2& c) const {
    return std::max({a.x, b.x, c.x}) >= clip.topLeft.x &&
           std::min({a.x, b.x, c.x}) <= clip.bottomRight.x &&
           std::max({a.y, b.y, c.y}) >= clip.topLeft.y &&
           std::min({a.y, b.y, c.y}) <= clip.bottomRight.y;
  }
  bool quad(unsigned i, unsigned end) const {
    return i + 6 <= end && list.IdxBuffer[i] == list.IdxBuffer[i + 3] &&
           list.IdxBuffer[i + 2] == list.IdxBuffer[i + 4];
  }
  std::string draw(unsigned begin, unsigned end) const {
    std::string out;
    const ImVec2 white = ImGui::GetIO().Fonts->TexUvWhitePixel;
    const auto icon = icons.find(cmd.GetTexID());
    for (unsigned i = begin; i + 3 <= end; i += 3) {
      const auto& a = vertex(i);
      const auto& b = vertex(i + 1);
      const auto& c = vertex(i + 2);
      if (!visible(a.pos, b.pos, c.pos)) {
        continue;
      }
      const bool solid = a.uv.x == white.x && a.uv.y == white.y;
      if (quad(i, end) && (icon != icons.end() || !solid)) {
        if (icon != icons.end()) {
          out += std::format("<use href=\"#{}\" transform=\"translate({} {}) scale({} {})\"/>",
                             icon->second, a.pos.x, a.pos.y, c.pos.x - a.pos.x, c.pos.y - a.pos.y);
        } else if (cmd.GetTexID() == ImGui::GetIO().Fonts->TexID) {
          out += AtlasQuad(a, c);
        }
        i += 3;
      } else if (cmd.GetTexID() == ImGui::GetIO().Fonts->TexID) {
        const unsigned alpha =
            (((a.col >> IM_COL32_A_SHIFT) & 255) + ((b.col >> IM_COL32_A_SHIFT) & 255) +
             ((c.col >> IM_COL32_A_SHIFT) & 255)) /
            3;
        const ImU32 color = (a.col & ~IM_COL32_A_MASK) | (alpha << IM_COL32_A_SHIFT);
        out += std::format("<path fill=\"{}\" d=\"M{:.2f} {:.2f}L{:.2f} {:.2f}L{:.2f} {:.2f}Z\"/>",
                           Color(color), a.pos.x, a.pos.y, b.pos.x, b.pos.y, c.pos.x, c.pos.y);
      }
    }
    return out;
  }
};
}  // namespace

std::string CaptureSessionUiShapes(const ImDrawList& list, unsigned firstIndex, const Box2d& crop,
                                   const std::map<ImTextureID, std::string>& icons) {
  std::string out;
  for (const auto& cmd : list.CmdBuffer) {
    const auto begin = std::max(firstIndex, cmd.IdxOffset), end = cmd.IdxOffset + cmd.ElemCount;
    if (cmd.UserCallback || begin >= end) {
      continue;
    }
    const Box2d clip(Vector2d(std::max<double>(crop.topLeft.x, cmd.ClipRect.x),
                              std::max<double>(crop.topLeft.y, cmd.ClipRect.y)),
                     Vector2d(std::min<double>(crop.bottomRight.x, cmd.ClipRect.z),
                              std::min<double>(crop.bottomRight.y, cmd.ClipRect.w)));
    if (clip.width() <= 0 || clip.height() <= 0) {
      continue;
    }
    const auto shapes = DrawSlice{list, cmd, clip, icons}.draw(begin, end);
    if (!shapes.empty()) {
      out += std::format(
          "<svg x=\"{}\" y=\"{}\" width=\"{}\" height=\"{}\" viewBox=\"{} {} {} {}\" "
          "overflow=\"hidden\">{}</svg>",
          clip.topLeft.x, clip.topLeft.y, clip.width(), clip.height(), clip.topLeft.x,
          clip.topLeft.y, clip.width(), clip.height(), shapes);
    }
  }
  return out;
}
namespace {
template <typename T>
void AppendBytes(std::vector<std::byte>& key, const T* data, std::size_t count = 1) {
  const auto bytes = std::as_bytes(std::span(data, count));
  key.insert(key.end(), bytes.begin(), bytes.end());
}

void AppendCommand(std::vector<std::byte>& key, const ImDrawList& list, const ImDrawCmd& cmd,
                   unsigned first) {
  const auto start = std::max(first, cmd.IdxOffset);
  const auto end = cmd.IdxOffset + cmd.ElemCount;
  if (cmd.UserCallback || start >= end) {
    return;
  }
  const unsigned count = end - start;
  const ImDrawIdx* indices = list.IdxBuffer.Data + start;
  const auto [lo, hi] = std::minmax_element(indices, indices + count);
  const auto texture = cmd.GetTexID();
  AppendBytes(key, &count);
  AppendBytes(key, &texture);
  AppendBytes(key, &cmd.ClipRect);
  AppendBytes(key, indices, count);
  AppendBytes(key, list.VtxBuffer.Data + cmd.VtxOffset + *lo, 1u + *hi - *lo);
}
}  // namespace

const std::string& SessionUiShapeCache::capture(const ImDrawList& list, unsigned firstIndex,
                                                const Box2d& crop,
                                                const std::map<ImTextureID, std::string>& icons) {
  next_.clear();
  AppendBytes(next_, &crop.topLeft.x);
  AppendBytes(next_, &crop.topLeft.y);
  AppendBytes(next_, &crop.bottomRight.x);
  AppendBytes(next_, &crop.bottomRight.y);
  const auto* atlas = ImGui::GetIO().Fonts;
  AppendBytes(next_, &atlas->TexID);
  AppendBytes(next_, &atlas->TexUvWhitePixel);
  for (const auto& cmd : list.CmdBuffer) {
    AppendCommand(next_, list, cmd, firstIndex);
  }
  if (next_ != last_ || icons != icons_) {
    markup_ = CaptureSessionUiShapes(list, firstIndex, crop, icons);
    next_.swap(last_);
    icons_ = icons;
  }
  return markup_;
}

}  // namespace donner::editor
