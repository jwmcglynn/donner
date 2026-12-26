#include "donner/svg/text/TextBackendFull.h"

#include <ft2build.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <functional>
#include <limits>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

#include FT_FREETYPE_H
#include FT_MULTIPLE_MASTERS_H
#include FT_OUTLINE_H
#include FT_PARAMETER_TAGS_H
#include FT_TRUETYPE_TABLES_H
#include <hb-ft.h>
#include <hb-ot.h>
#include <hb.h>

#include "donner/base/Mutex.h"
#include "donner/base/Utf8.h"
#include "donner/svg/text/BitmapGlyphUtils.h"
#include "donner/svg/text/CbdtGlyph.h"
#include "donner/svg/text/OpenTypeVariations.h"
#include "donner/svg/text/SbixGlyph.h"

namespace donner::svg {

namespace {

int16_t ReadInt16Be(std::span<const uint8_t> data, size_t offset) {
  return static_cast<int16_t>(
      static_cast<uint16_t>((static_cast<uint16_t>(data[offset]) << 8) | data[offset + 1]));
}

/// Read the exact design-unit denominator without a pixel-scale round trip.
int ReadUnitsPerEm(const FontManager& manager, FontHandle font) {
  const auto head = manager.sfntTable(font, "head");
  return head && head->size() >= 20 ? static_cast<uint16_t>(ReadInt16Be(*head, 18)) : 0;
}

/// Process-global mutex serializing FT_Library face creation/destruction and MM_Var operations.
/// FreeType's FT_Library is not thread-safe for concurrent FT_Open_Face / FT_Done_Face calls.
Mutex& FreeTypeLibraryMutex() {
  static Mutex* const mutex = new Mutex();
  return *mutex;
}

/// Lazily-initialized FreeType library (process-global, never destroyed).
FT_Library getFtLibrary() {
  static FT_Library lib = [] {
    FT_Library l = nullptr;
    FT_Init_FreeType(&l);
    return l;
  }();
  return lib;
}

/// Returns true if the codepoint belongs to a cursive/joining script where letter-spacing
/// should be suppressed (CSS Text §8.1: "cursive scripts ... must not use letter-spacing").
/// This covers Arabic, Syriac, N'Ko, Mandaic, and similar connecting scripts.
bool isCursiveScript(uint32_t cp) {
  // Arabic (0600-06FF), Arabic Supplement (0750-077F), Arabic Extended-A (08A0-08FF),
  // Arabic Presentation Forms-A (FB50-FDFF), Arabic Presentation Forms-B (FE70-FEFF).
  if ((cp >= 0x0600 && cp <= 0x06FF) || (cp >= 0x0750 && cp <= 0x077F) ||
      (cp >= 0x08A0 && cp <= 0x08FF) || (cp >= 0xFB50 && cp <= 0xFDFF) ||
      (cp >= 0xFE70 && cp <= 0xFEFF)) {
    return true;
  }
  // Syriac (0700-074F), Syriac Supplement (0860-086F).
  if ((cp >= 0x0700 && cp <= 0x074F) || (cp >= 0x0860 && cp <= 0x086F)) {
    return true;
  }
  // N'Ko (07C0-07FF).
  if (cp >= 0x07C0 && cp <= 0x07FF) {
    return true;
  }
  // Mandaic (0840-085F).
  if (cp >= 0x0840 && cp <= 0x085F) {
    return true;
  }
  return false;
}

bool HasCachedOutlineTables(const FontManager& fontManager, FontHandle font) {
  return fontManager.sfntTable(font, "glyf").has_value() ||
         fontManager.sfntTable(font, "CFF ").has_value() ||
         fontManager.sfntTable(font, "CFF2").has_value();
}

bool CanDecodeGlyphOutline(const FontManager& fontManager, FontHandle font, int glyphIndex,
                           float scale) {
  return glyphIndex >= 0 && std::isfinite(scale) && scale >= 0.0f &&
         (fontManager.isTrustedFont(font) ||
          fontManager.glyphOutlineComplexity(font, glyphIndex).has_value());
}

/// Decides whether one glyph of the current face may be loaded.
using GlyphLoadAdmission = std::function<bool(int)>;

/// Measure a glyph's top bearing in unscaled design units.
int MeasureGlyphTopBearing(const GlyphLoadAdmission& admit, hb_font_t* font, FT_ULong codepoint) {
  if (!font) {
    return 0;
  }
  FT_Face face = hb_ft_font_get_ft_face(font);
  if (!face) {
    return 0;
  }
  const FT_UInt glyph = FT_Get_Char_Index(face, codepoint);
  if (glyph == 0 || !admit(static_cast<int>(glyph))) {
    return 0;
  }
  if (FT_Load_Glyph(face, glyph, FT_LOAD_NO_SCALE | FT_LOAD_NO_HINTING | FT_LOAD_NO_BITMAP)) {
    return 0;
  }
  const FT_Pos top = face->glyph->metrics.horiBearingY;
  return top > 0 && top <= std::numeric_limits<int>::max() ? static_cast<int>(top) : 0;
}

/// Measure the lowercase x top in unscaled design units when the font omits sxHeight.
int MeasureXHeight(const GlyphLoadAdmission& admit, hb_font_t* font) {
  return MeasureGlyphTopBearing(admit, font, 'x');
}

/// Measure the uppercase O top in unscaled design units when the font omits sCapHeight.
int MeasureCapHeight(const GlyphLoadAdmission& admit, hb_font_t* font) {
  return MeasureGlyphTopBearing(admit, font, 'O');
}

/// Checks the exclusive fixed-point bound before converting to FreeType's signed integer type.
std::optional<FT_F26Dot6> CheckedCharacterSize(float sizePx) {
  const double fixedSize = static_cast<double>(sizePx) * 64.0;
  // The integer maximum can round upward to an out-of-range power of two in floating point.
  const double exclusiveLimit = std::ldexp(1.0, std::numeric_limits<FT_F26Dot6>::digits);
  if (!std::isfinite(fixedSize) || sizePx <= 0.0f || fixedSize >= exclusiveLimit) {
    return std::nullopt;
  }
  return static_cast<FT_F26Dot6>(fixedSize);
}

/**
 * FreeType and HarfBuzz quantize advances, offsets and outline points to 1/64 pixel of the face
 * size. A scalable face is sized at up to this multiple of the text size (and at least
 * `kMinimumOversampledFaceSizePx` for tiny font sizes such as `font-size="0.24"` under
 * `scale(100)`), so that quantization stays near 1/1024 pixel of the text size instead of adding
 * up to 1/128 pixel per glyph along a run or distorting magnified tiny outlines.
 */
constexpr double kScalableFaceOversample = 16.0;

constexpr double kMinimumOversampledFaceSizePx = 256.0;

constexpr double kMaximumOversampledFaceSizePx = 2048.0;

/// Use a whole multiple so positions exact at the requested size remain exact. FreeType returns
/// advances to HarfBuzz in signed 16.16 pixels. A wide glyph can reach that limit even below
/// the normal face-size cap. Round the cap down to whole ppem for faces that grid-fit the size.
double ScalableFaceOversample(FT_Face face, float textSizePx) {
  // FT_Face exposes a signed short for max_advance_width. Read the unsigned OpenType metric
  // directly so that widths above 32767 font units still constrain the scale.
  const auto* hhea = static_cast<const TT_HoriHeader*>(FT_Get_Sfnt_Table(face, FT_SFNT_HHEA));
  unsigned int maxAdvance = std::numeric_limits<uint16_t>::max();
  if (hhea && hhea->advance_Width_Max && !FT_HAS_MULTIPLE_MASTERS(face)) {
    // Static header maxima need not describe a variation instance.
    const auto* vhea = static_cast<const TT_VertHeader*>(FT_Get_Sfnt_Table(face, FT_SFNT_VHEA));
    unsigned int verticalAdvance;
    if (FT_HAS_VERTICAL(face) && vhea) {
      verticalAdvance = vhea->advance_Height_Max;
    } else {
      // FreeType synthesizes missing vertical advances from the typographic line height.
      const auto* os2 = static_cast<const TT_OS2*>(FT_Get_Sfnt_Table(face, FT_SFNT_OS2));
      verticalAdvance = os2 && os2->version != 0xFFFF
                            ? std::abs(os2->sTypoAscender - os2->sTypoDescender)
                            : std::abs(hhea->Ascender - hhea->Descender);
    }
    maxAdvance = std::max<unsigned int>(hhea->advance_Width_Max, verticalAdvance);
  }
  constexpr double kMaxAdvancePx = 32767.0;
  const double maxFacePx = std::min(kMaximumOversampledFaceSizePx,
                                    std::floor(kMaxAdvancePx * face->units_per_EM / maxAdvance));
  const double maxOversample = std::floor(maxFacePx / textSizePx);
  if (!std::isfinite(maxOversample) || maxOversample <= 1.0) {
    return 1.0;
  }
  const double desiredOversample =
      std::max(kScalableFaceOversample, std::ceil(kMinimumOversampledFaceSizePx / textSizePx));
  return std::clamp(desiredOversample, 1.0, maxOversample);
}

/// Applies HarfBuzz's pending update of the FreeType face now. The update clears the transform,
/// which holds a synthetic slant, so this restores it.
void UpdateFaceFromHarfBuzz(hb_font_t* font, FT_Face face) {
  FT_Matrix matrix;
  FT_Vector offset;
  FT_Get_Transform(face, &matrix, &offset);
  hb_ft_hb_font_changed(font);
  FT_Set_Transform(face, &matrix, &offset);
}

/// Gives HarfBuzz the size of \p face.
void UpdateHarfBuzzSize(hb_font_t* font, FT_Face face) {
  if (!FT_HAS_MULTIPLE_MASTERS(face)) {
    hb_ft_font_changed(font);
    return;
  }
  // `hb_ft_font_changed` computes the same scale. When HarfBuzz is built with
  // `HAVE_FT_GET_VAR_BLEND_COORDINATES`, it also copies every named instance and replaces
  // HarfBuzz's coordinates.
  const auto scale = [&](FT_Fixed value) {
    const std::uint64_t product =
        static_cast<std::uint64_t>(value) * static_cast<std::uint64_t>(face->units_per_EM);
    return static_cast<int>((product + (1u << 15u)) >> 16u);
  };
  hb_font_set_scale(font, scale(face->size->metrics.x_scale), scale(face->size->metrics.y_scale));
  UpdateFaceFromHarfBuzz(font, face);
}

/**
 * Sets a scalable face's checked size and refreshes HarfBuzz only after FreeType accepts it.
 *
 * @param sizePx Size to shape or outline at.
 * @param textSizePx Size of the text \p sizePx is derived from, such as the full size of
 *   synthesized small caps; it selects the oversampling, so both sizes share one pixel scale.
 */
bool SetScalableFaceSize(hb_font_t* font, FT_Face face, float sizePx, float textSizePx) {
  if (!face || !CheckedCharacterSize(sizePx) || !CheckedCharacterSize(textSizePx)) {
    return false;
  }
  if (FT_IS_SCALABLE(face)) {
    const auto characterSize =
        CheckedCharacterSize(static_cast<float>(sizePx * ScalableFaceOversample(face, textSizePx)));
    if (!characterSize || FT_Set_Char_Size(face, 0, *characterSize, 72, 72) != 0) {
      return false;
    }
    UpdateHarfBuzzSize(font, face);
  }
  return true;
}

bool SetScalableFaceSize(hb_font_t* font, FT_Face face, float sizePx) {
  return SetScalableFaceSize(font, face, sizePx, sizePx);
}

/// Prepares either a scalable size or the existing bitmap strike for a shaping operation.
bool PrepareShapingSize(hb_font_t* font, FT_Face face, float sizePx) {
  if (!SetScalableFaceSize(font, face, sizePx)) {
    return false;
  }
  if (!FT_IS_SCALABLE(face)) {
    if (face->num_fixed_sizes <= 0 || FT_Select_Size(face, 0) != 0) {
      return false;
    }
    hb_ft_font_changed(font);
  }
  return true;
}

std::optional<float> CheckedFontSizePx(float scale, unsigned int unitsPerEm) {
  const double fontSizePx = static_cast<double>(scale) * unitsPerEm;
  if (!std::isfinite(fontSizePx) || fontSizePx <= 0.0 ||
      fontSizePx > static_cast<double>(std::numeric_limits<float>::max())) {
    return std::nullopt;
  }
  const float result = static_cast<float>(fontSizePx);
  return CheckedCharacterSize(result) ? std::optional<float>(result) : std::nullopt;
}

/// Small-caps synthesis scale factor.
constexpr float kSmallCapScale = 0.8f;

/// Decode a single UTF-8 codepoint from a byte offset in a string.
uint32_t decodeCodepointAt(std::string_view str, size_t byteOffset) {
  if (byteOffset >= str.size()) {
    return 0;
  }

  const auto [cp, /*length*/ _] = Utf8::NextCodepoint(str.substr(byteOffset));
  return static_cast<uint32_t>(cp);
}

/**
 * Document pixels per HarfBuzz position unit for text of \p fontSizePx at the face's current size.
 * `hb_ft_font_changed` sets a scalable face's HarfBuzz scale to the em size FreeType applied, in
 * 1/64 pixel units of the face size; the rounded `x_ppem` is not that size. A bitmap strike uses
 * its ppem.
 */
double pixelScaleForFaceSize(hb_font_t* hbFont, FT_Face ftFace, float fontSizePx, bool useXAxis) {
  if (!ftFace || !ftFace->size) {
    return 1.0 / 64.0;
  }

  if (FT_IS_SCALABLE(ftFace)) {
    int scaleX = 0;
    int scaleY = 0;
    hb_font_get_scale(hbFont, &scaleX, &scaleY);
    const int unitsPerEm = std::abs(useXAxis ? scaleX : scaleY);
    if (unitsPerEm > 0) {
      return static_cast<double>(fontSizePx) / static_cast<double>(unitsPerEm);
    }
  }

  const unsigned int ppem = useXAxis ? ftFace->size->metrics.x_ppem : ftFace->size->metrics.y_ppem;
  if (ppem == 0) {
    return 1.0 / 64.0;
  }

  return static_cast<double>(fontSizePx) / (static_cast<double>(ppem) * 64.0);
}

}  // namespace

// ---------------------------------------------------------------------------
// HbFontEntry
// ---------------------------------------------------------------------------

/// Internal storage for a HarfBuzz font object backed by FreeType.
/// The hb_font_t is created via hb_ft_font_create_referenced(), which holds a reference to the
/// FT_Face. We also hold our own reference (from FT_Open_Face). Destruction order: destroy
/// hb_font first (decrefs FT_Face from 2->1), then FT_Done_Face (decrefs 1->0, frees).
struct TextBackendFull::HbFontEntry {
  struct AxisRange {
    FT_ULong tag = 0;
    double minimum = 0.0;
    double maximum = 0.0;
  };

  HbFontEntry() = default;
  HbFontEntry(const HbFontEntry&) = delete;
  HbFontEntry& operator=(const HbFontEntry&) = delete;

  HbFontEntry(HbFontEntry&& other) noexcept
      : font(other.font),
        ftFace(other.ftFace),
        syntheticBold(other.syntheticBold),
        syntheticOblique(other.syntheticOblique),
        blended(other.blended),
        variations(other.variations),
        axes(std::move(other.axes)),
        coordinateChanges(other.coordinateChanges),
        fontData(std::move(other.fontData)),
        declaredRanges(other.declaredRanges),
        loadComplexities(std::move(other.loadComplexities)),
        loadComplexityCoordinates(std::move(other.loadComplexityCoordinates)),
        loadComplexityVariations(std::move(other.loadComplexityVariations)) {
    other.font = nullptr;
    other.ftFace = nullptr;
  }

  HbFontEntry& operator=(HbFontEntry&& other) noexcept {
    if (this == &other) {
      return *this;
    }

    reset();

    font = other.font;
    ftFace = other.ftFace;
    syntheticBold = other.syntheticBold;
    syntheticOblique = other.syntheticOblique;
    blended = other.blended;
    variations = other.variations;
    axes = std::move(other.axes);
    coordinateChanges = other.coordinateChanges;
    fontData = std::move(other.fontData);
    declaredRanges = other.declaredRanges;
    loadComplexities = std::move(other.loadComplexities);
    loadComplexityCoordinates = std::move(other.loadComplexityCoordinates);
    loadComplexityVariations = std::move(other.loadComplexityVariations);
    other.font = nullptr;
    other.ftFace = nullptr;
    return *this;
  }

  void reset() noexcept {
    if (!font && !ftFace) {
      return;
    }
    // Hold FreeTypeLibraryMutex across both hb_font_destroy and FT_Done_Face because HarfBuzz's
    // hb_ft_font_create_referenced holds a FreeType face reference whose destroy callback calls
    // FT_Done_Face when the last reference drops.
    std::lock_guard<Mutex> lock(FreeTypeLibraryMutex());
    if (font) {
      hb_font_destroy(font);
      font = nullptr;
    }
    if (ftFace) {
      FT_Done_Face(ftFace);
      ftFace = nullptr;
    }
  }

  hb_font_t* font = nullptr;
  FT_Face ftFace = nullptr;
  bool syntheticBold = false;
  bool syntheticOblique = false;
  /// Whether FreeType has coordinates for this face. It then applies variation data to every glyph
  /// it loads, also after the coordinates return to their defaults.
  bool blended = false;
  /// Font-wide variation work of a document font; zero for a trusted one.
  fonts::FontVariationProfile variations;
  /// Tags and ranges of the face's axes, read when an instance is first selected.
  std::vector<AxisRange> axes;
  /// Number of times that coordinates were set.
  std::size_t coordinateChanges = 0;
  /// Bytes that FreeType reads when they are not the font manager's own.
  std::vector<std::uint8_t> fontData;
  /// Ranges of the face's `@font-face` rule, which limit automatic coordinates.
  DeclaredAxisRanges declaredRanges;
  /// Load complexities measured at \ref loadComplexityCoordinates, including rejected glyphs.
  std::unordered_map<int, std::optional<FontManager::GlyphOutlineComplexity>> loadComplexities;
  /// Normalized 16.16 coordinates of the face when it was measured.
  std::vector<std::int32_t> loadComplexityCoordinates;
  /// Last request that selected \ref loadComplexityCoordinates.
  FontVariationSettings loadComplexityVariations;

  /// Selects the measurements for \p coordinates and discards those for any other instance.
  void selectComplexities(std::vector<std::int32_t> coordinates,
                          const FontVariationSettings& variations) {
    if (loadComplexityCoordinates != coordinates) {
      loadComplexities.clear();
      loadComplexityCoordinates = std::move(coordinates);
    }
    loadComplexityVariations = variations;
  }

  ~HbFontEntry() { reset(); }
};

struct TextBackendFull::VariationGuard {
  VariationGuard(HbFontEntry* entry, const FontVariationSettings* settings)
      : entry(entry), active(apply(settings)) {}
  VariationGuard(const VariationGuard&) = delete;
  VariationGuard& operator=(const VariationGuard&) = delete;

  static bool eligible(const HbFontEntry* entry, const FontVariationSettings* settings) {
    return entry && entry->font && entry->ftFace && settings && !settings->empty() &&
           FT_HAS_MULTIPLE_MASTERS(entry->ftFace);
  }

  /// Steps to select an instance and to restore the previous one.
  static std::size_t work(const HbFontEntry& entry, const FontVariationSettings& settings) {
    return eligible(&entry, &settings) ? 2 * entry.variations.instanceSteps : 0;
  }

  /// Charges \ref work before a guard is made.
  static bool admit(const HbFontEntry& entry, const FontVariationSettings& settings,
                    ShapingContext::WorkBudget& budget) {
    const std::size_t steps = work(entry, settings);
    return steps == 0 || budget.consumeGlyphOutline(0, steps);
  }

  bool apply(const FontVariationSettings* settings) {
    if (!eligible(entry, settings)) {
      return false;
    }
    std::lock_guard<Mutex> lock(FreeTypeLibraryMutex());
    if (entry->axes.empty() && !readAxes(entry)) {
      return false;
    }
    return applyAxes(*settings);
  }

  /// Reads the axis ranges once, because FreeType copies every named instance with them.
  static bool readAxes(HbFontEntry* entry) {
    FT_MM_Var* variation = nullptr;
    if (FT_Get_MM_Var(entry->ftFace, &variation) != 0 || !variation) {
      return false;
    }
    if (variation->num_axis <= FontVariationSettings::kMaximumAxes) {
      for (FT_UInt index = 0; index < variation->num_axis; ++index) {
        const FT_Var_Axis& axis = variation->axis[index];
        entry->axes.push_back({axis.tag, static_cast<double>(axis.minimum) / 65536.0,
                               static_cast<double>(axis.maximum) / 65536.0});
      }
    }
    FT_Done_MM_Var(getFtLibrary(), variation);
    return !entry->axes.empty();
  }

  bool applyAxes(const FontVariationSettings& settings) {
    previous.resize(entry->axes.size());
    if (FT_Get_Var_Design_Coordinates(entry->ftFace, static_cast<FT_UInt>(previous.size()),
                                      previous.data()) != 0) {
      previous.clear();
      return false;
    }
    current = previous;
    for (std::size_t index = 0; index < entry->axes.size(); ++index) {
      const HbFontEntry::AxisRange& axis = entry->axes[index];
      if (const FontVariationAxis* requested = settings.find(axis.tag)) {
        const double clamped =
            std::clamp(entry->declaredRanges.resolve(*requested), axis.minimum, axis.maximum);
        current[index] = static_cast<FT_Fixed>(std::llround(clamped * 65536.0));
      }
    }
    entry->blended = true;
    if (!select(entry, current)) {
      (void)select(entry, previous);
      previous.clear();
      current.clear();
      return false;
    }
    return true;
  }

  void syncHarfBuzz() const {
    if (active) {
      settle(entry, current);
    }
  }

  ~VariationGuard() {
    if (!active) {
      return;
    }
    std::lock_guard<Mutex> lock(FreeTypeLibraryMutex());
    (void)select(entry, previous);
  }

  /// Sets FreeType and HarfBuzz to the same instance.
  static bool select(HbFontEntry* entry, std::vector<FT_Fixed>& coordinates) {
    if (FT_Set_Var_Design_Coordinates(entry->ftFace, static_cast<FT_UInt>(coordinates.size()),
                                      coordinates.data()) != 0) {
      return false;
    }
    settle(entry, coordinates);
    return true;
  }

  /// Applies HarfBuzz's pending update of the FreeType face now, and sets HarfBuzz's coordinates
  /// unless it already has them.
  ///
  /// HarfBuzz otherwise makes that update in its next metric callback, after the first glyph is
  /// measured. A HarfBuzz built with `HAVE_FT_GET_VAR_BLEND_COORDINATES` also sets the face's
  /// coordinates in that update.
  static void settle(HbFontEntry* entry, const std::vector<FT_Fixed>& coordinates) {
    std::array<float, FontVariationSettings::kMaximumAxes> requested{};
    std::transform(coordinates.begin(), coordinates.end(), requested.begin(),
                   [](FT_Fixed value) { return static_cast<float>(value) / 65536.0f; });
    unsigned int count = 0;
    const float* selected = hb_font_get_var_coords_design(entry->font, &count);
    if (!selected || !std::equal(selected, selected + count, requested.begin(),
                                 requested.begin() + coordinates.size())) {
      hb_font_set_var_coords_design(entry->font, requested.data(),
                                    static_cast<unsigned int>(coordinates.size()));
      ++entry->coordinateChanges;
    }
    UpdateFaceFromHarfBuzz(entry->font, entry->ftFace);
  }

  HbFontEntry* entry = nullptr;
  std::vector<FT_Fixed> previous;
  std::vector<FT_Fixed> current;
  bool active = false;
};

namespace {

bool CanCreateHbFont(const FontManager& fontManager, FontHandle handle) {
  return handle && fontManager.isValidatedFont(handle) &&
         (fontManager.isTrustedFont(handle) || HasCachedOutlineTables(fontManager, handle));
}

// FreeType exposes an sbix face as fixed-size by default, even when the font supplies
// scalable outlines. Shape against the scalable face so bitmap strike selection cannot alter
// advances or anchor placement. The bounded sbix decoder reads the original table separately.
FT_Error OpenShapingFace(std::span<const uint8_t> data, bool useOutlineMetrics, FT_Face* face) {
  FT_Parameter ignoreSbix{FT_PARAM_TAG_IGNORE_SBIX, nullptr};
  FT_Open_Args args{};
  args.flags = FT_OPEN_MEMORY;
  args.memory_base = data.data();
  args.memory_size = static_cast<FT_Long>(data.size());
  if (useOutlineMetrics) {
    args.flags |= FT_OPEN_PARAMS;
    args.num_params = 1;
    args.params = &ignoreSbix;
  }
  std::lock_guard<Mutex> lock(FreeTypeLibraryMutex());
  return FT_Open_Face(getFtLibrary(), &args, 0, face);
}

/// Copies a font without the variation data that \p profile clears. Returns an empty list when it
/// clears none.
std::vector<std::uint8_t> CopyWithoutClearedBytes(std::span<const std::uint8_t> source,
                                                  const fonts::FontVariationProfile& profile) {
  if (profile.cleared.empty()) {
    return {};
  }
  std::vector<std::uint8_t> data(source.begin(), source.end());
  for (const auto& [offset, length] : profile.cleared) {
    std::fill_n(data.begin() + static_cast<std::ptrdiff_t>(offset), length, std::uint8_t{0});
  }
  return data;
}

void SetInitialFaceSize(FT_Face face) {
  if (face->num_fixed_sizes > 0 && !FT_IS_SCALABLE(face)) {
    FT_Select_Size(face, 0);
  } else {
    FT_Set_Char_Size(face, 0, 16 * 64, 72, 72);
  }
}

}  // namespace

// ---------------------------------------------------------------------------
// Construction / destruction
// ---------------------------------------------------------------------------

TextBackendFull::TextBackendFull(FontManager& fontManager, Registry& registry)
    : fontManager_(fontManager), registry_(registry) {}

TextBackendFull::~TextBackendFull() = default;

bool TextBackendFull::embeddedBitmapLoadingDisabledForTesting(FontHandle font) const {
  hb_font_t* hbFont = getOrCreateHbFont(font);
  return hbFont && (hb_ft_font_get_load_flags(hbFont) & FT_LOAD_NO_BITMAP) != 0;
}

namespace {

FT_Int32 FreeTypeLoadFlags(const FontManager& fontManager, FontHandle font) {
  return FT_LOAD_NO_HINTING |
         (fontManager.isTrustedFont(font) ? FT_Int32{0} : FT_Int32{FT_LOAD_NO_BITMAP});
}

constexpr FT_ULong Tag(char a, char b, char c, char d) {
  return (static_cast<FT_ULong>(a) << 24) | (static_cast<FT_ULong>(b) << 16) |
         (static_cast<FT_ULong>(c) << 8) | static_cast<FT_ULong>(d);
}

struct AppliedVariationAxes {
  bool weight = false;
  bool style = false;
};

AppliedVariationAxes SetRequestedVariationAxes(FT_Library library, FT_Face face,
                                               const FontFaceRequest& request) {
  if (!FT_HAS_MULTIPLE_MASTERS(face)) {
    return {};
  }
  std::lock_guard<Mutex> lock(FreeTypeLibraryMutex());
  FT_MM_Var* variation = nullptr;
  if (FT_Get_MM_Var(face, &variation) != 0 || variation == nullptr) {
    return {};
  }
  AppliedVariationAxes applied;
  constexpr FT_UInt kMaximumAxes = 32;
  if (variation->num_axis <= kMaximumAxes) {
    std::vector<FT_Fixed> coordinates;
    coordinates.reserve(variation->num_axis);
    for (FT_UInt index = 0; index < variation->num_axis; ++index) {
      const FT_Var_Axis& axis = variation->axis[index];
      FT_Fixed value = axis.def;
      if (axis.tag == Tag('w', 'g', 'h', 't')) {
        value = static_cast<FT_Fixed>(std::clamp(request.weight, 1, 1000)) << 16;
        applied.weight = true;
      } else if (axis.tag == Tag('i', 't', 'a', 'l')) {
        value = request.style == FontStyle::Normal ? 0 : (1 << 16);
        applied.style = true;
      } else if (axis.tag == Tag('s', 'l', 'n', 't') && request.style != FontStyle::Normal) {
        value = -(10 << 16);
        applied.style = true;
      }
      coordinates.push_back(std::clamp(value, axis.minimum, axis.maximum));
    }
    if (FT_Set_Var_Design_Coordinates(face, variation->num_axis, coordinates.data()) != 0) {
      applied = {};
    }
  }
  FT_Done_MM_Var(library, variation);
  return applied;
}

void ConfigureProviderFace(const FontManager& fontManager, FontHandle handle, FT_Face face,
                           bool* syntheticBold, bool* syntheticOblique) {
  const auto request = fontManager.providerFaceRequest(handle);
  if (!request.has_value()) {
    return;
  }
  const AppliedVariationAxes axes = SetRequestedVariationAxes(getFtLibrary(), face, *request);
  const bool catalog = fontManager.isImmutableCatalogFont(handle);
  const bool generic = fontManager.isGenericSansProviderFont(handle);
  const bool intrinsicBold = (face->style_flags & FT_STYLE_FLAG_BOLD) != 0;
  const bool intrinsicItalic = (face->style_flags & FT_STYLE_FLAG_ITALIC) != 0;
  *syntheticBold = (catalog || generic) && request->weight >= 600 && !axes.weight && !intrinsicBold;
  if (request->style != FontStyle::Normal && !axes.style && !intrinsicItalic &&
      (catalog || generic)) {
    FT_Matrix italicFromUpright{1 << 16, static_cast<FT_Fixed>(0.22 * (1 << 16)), 0, 1 << 16};
    FT_Set_Transform(face, &italicFromUpright, nullptr);
    *syntheticOblique = true;
  }
}

}  // namespace

// ---------------------------------------------------------------------------
// Font cache
// ---------------------------------------------------------------------------

hb_font_t* TextBackendFull::getOrCreateHbFont(FontHandle handle) const {
  HbFontEntry* entry = getOrCreateHbFontEntry(handle);
  return entry ? entry->font : nullptr;
}

TextBackendFull::HbFontEntry* TextBackendFull::getOrCreateHbFontEntry(FontHandle handle) const {
  if (!handle) {
    return nullptr;
  }
  if (auto* entry = registry_.try_get<HbFontEntry>(handle.entity())) {
    return entry;
  }
  if (!CanCreateHbFont(fontManager_, handle)) {
    // Bitmap-only fonts can cause FreeType to decompress embedded PNG strikes from HarfBuzz
    // metric callbacks. Reject document-provided bitmap fonts before constructing an FT_Face.
    return nullptr;
  }

  // Create a FreeType face from the raw font data, then wrap it with HarfBuzz. This exact
  // whole-font span is also the safe CFF boundary; unlike stb_truetype, FreeType does not invent a
  // larger CFF table span past the caller-owned allocation.
  HbFontEntry entry;
  entry.variations = fontManager_.variationProfile(handle);
  entry.fontData = CopyWithoutClearedBytes(fontManager_.fontData(handle), entry.variations);
  const auto data = entry.fontData.empty() ? fontManager_.fontData(handle)
                                           : std::span<const uint8_t>(entry.fontData);
  if (data.empty() || data.size() > static_cast<size_t>(std::numeric_limits<FT_Long>::max())) {
    return nullptr;
  }

  // The memory face borrows its input. FontManager or the entry owns it for the face's lifetime.
  const bool useOutlineMetrics = fontManager_.sfntTable(handle, "sbix").has_value() &&
                                 HasCachedOutlineTables(fontManager_, handle);
  const FT_Error err = OpenShapingFace(data, useOutlineMetrics, &entry.ftFace);
  if (err != 0) {
    return nullptr;
  }
  ConfigureProviderFace(fontManager_, handle, entry.ftFace, &entry.syntheticBold,
                        &entry.syntheticOblique);
  entry.declaredRanges = fontManager_.declaredAxisRanges(handle);
  entry.blended =
      FT_HAS_MULTIPLE_MASTERS(entry.ftFace) && fontManager_.providerFaceRequest(handle).has_value();

  // Set a default size (will be overridden per shaping call).
  // For bitmap-only fonts (CBDT), use FT_Select_Size to pick the first strike;
  // FT_Set_Char_Size fails for non-scalable fonts.
  SetInitialFaceSize(entry.ftFace);

  // Create HarfBuzz font backed by FreeType for GSUB/GPOS shaping.
  entry.font = hb_ft_font_create_referenced(entry.ftFace);
  if (!entry.font) {
    return nullptr;
  }

  // Disable hinting for glyph outline extraction so outlines match raw font data
  // (consistent with stb_truetype and resvg's ttf-parser). Hinting changes glyph
  // proportions, causing width/height mismatches against reference renderers.
  hb_ft_font_set_load_flags(entry.font, FreeTypeLoadFlags(fontManager_, handle));
  auto& cached = registry_.emplace<HbFontEntry>(handle.entity(), std::move(entry));
  return &cached;
}

// ---------------------------------------------------------------------------
// Font metrics
// ---------------------------------------------------------------------------

namespace {

void PopulateOs2Heights(const FontManager& fontManager, FontHandle font, FontVMetrics& metrics) {
  // x-height (`sxHeight`, offset 86) and cap-height (`sCapHeight`, offset 88) from the OS/2
  // table, present in version >= 2.
  const auto os2 = fontManager.sfntTable(font, "OS/2");
  if (!os2 || os2->size() < 88) {
    return;
  }
  const uint16_t os2Version = static_cast<uint16_t>(ReadInt16Be(*os2, 0));
  if (os2Version < 2) {
    return;
  }
  metrics.xHeight = ReadInt16Be(*os2, 86);
  if (os2->size() >= 90) {
    metrics.capHeight = ReadInt16Be(*os2, 88);
  }
}

void FillMissingXAndCapHeights(const GlyphLoadAdmission& admit, hb_font_t* hbFont,
                               FontVMetrics& metrics) {
  if (metrics.xHeight <= 0) {
    metrics.xHeight = MeasureXHeight(admit, hbFont);
  }
  if (metrics.capHeight <= 0) {
    metrics.capHeight = MeasureCapHeight(admit, hbFont);
  }
  if (metrics.capHeight <= 0 && metrics.ascent > 0) {
    metrics.capHeight = metrics.ascent;
  }
}

}  // namespace

FontVMetrics TextBackendFull::fontVMetrics(FontHandle font) const {
  // Read from the raw font data's hhea table to match stb_truetype's behavior.
  // FreeType's FT_Face->ascender may come from OS/2 instead of hhea, causing mismatches.
  if (!fontManager_.isValidatedFont(font)) {
    return {};
  }

  const auto admit = [&](int glyphIndex) {
    HbFontEntry* entry = getOrCreateHbFontEntry(font);
    return entry && CanDecodeGlyphOutline(fontManager_, font, glyphIndex, 1.0f) &&
           admitGlyphLoad(font, *entry, glyphIndex, {});
  };
  const auto hhea = fontManager_.sfntTable(font, "hhea");
  if (hhea && hhea->size() >= 10) {
    FontVMetrics metrics;
    metrics.ascent = ReadInt16Be(*hhea, 4);
    metrics.descent = ReadInt16Be(*hhea, 6);
    metrics.lineGap = ReadInt16Be(*hhea, 8);
    metrics.unitsPerEm = ReadUnitsPerEm(fontManager_, font);
    PopulateOs2Heights(fontManager_, font, metrics);
    if (metrics.xHeight <= 0 || metrics.capHeight <= 0) {
      FillMissingXAndCapHeights(admit, getOrCreateHbFont(font), metrics);
    }
    return metrics;
  }

  // Fallback to FreeType if hhea not found.
  hb_font_t* hbFont = getOrCreateHbFont(font);
  FT_Face ftFace = hbFont ? hb_ft_font_get_ft_face(hbFont) : nullptr;
  if (!ftFace) {
    return {};
  }
  FontVMetrics metrics;
  metrics.ascent = ftFace->ascender;
  metrics.descent = ftFace->descender;
  metrics.lineGap = ftFace->height - (ftFace->ascender - ftFace->descender);
  metrics.unitsPerEm = ftFace->units_per_EM;
  FillMissingXAndCapHeights(admit, hbFont, metrics);
  return metrics;
}

float TextBackendFull::scaleForPixelHeight(FontHandle font, float pixelHeight) const {
  // Match FontManager::scaleForPixelHeight semantics: em-based scaling.
  // pixelHeight / units_per_em maps 1 em to the given pixel height.
  return scaleForEmToPixels(font, pixelHeight);
}

float TextBackendFull::scaleForEmToPixels(FontHandle font, float pixelHeight) const {
  hb_font_t* hbFont = getOrCreateHbFont(font);
  if (!hbFont) {
    return 0.0f;
  }

  // Use HarfBuzz's upem (from the head table) instead of FreeType's units_per_EM,
  // because FreeType sets units_per_EM = 0 for non-scalable (bitmap-only) fonts like
  // CBDT color emoji. HarfBuzz reads the head table independently.
  const unsigned int upem = hb_face_get_upem(hb_font_get_face(hbFont));
  if (upem == 0) {
    return 0.0f;
  }

  return pixelHeight / static_cast<float>(upem);
}

// ---------------------------------------------------------------------------
// Table-derived metrics
// ---------------------------------------------------------------------------

std::optional<UnderlineMetrics> TextBackendFull::underlineMetrics(FontHandle font) const {
  // Read from the raw 'post' table to match TextBackendSimple's behavior exactly.
  // FreeType's FT_Face->underline_position may differ from the raw table values.
  if (!fontManager_.isValidatedFont(font)) {
    return std::nullopt;
  }

  const auto post = fontManager_.sfntTable(font, "post");
  if (!post || post->size() < 12) {
    return std::nullopt;
  }

  UnderlineMetrics metrics;
  metrics.position = static_cast<double>(ReadInt16Be(*post, 8));
  metrics.thickness = static_cast<double>(ReadInt16Be(*post, 10));
  return metrics;
}

std::optional<UnderlineMetrics> TextBackendFull::strikeoutMetrics(FontHandle font) const {
  hb_font_t* hbFont = getOrCreateHbFont(font);
  if (!hbFont) {
    return std::nullopt;
  }

  FT_Face ftFace = hb_ft_font_get_ft_face(hbFont);
  if (!ftFace) {
    return std::nullopt;
  }

  auto* os2 = static_cast<TT_OS2*>(FT_Get_Sfnt_Table(ftFace, FT_SFNT_OS2));
  if (!os2) {
    return std::nullopt;
  }

  UnderlineMetrics metrics;
  metrics.position = static_cast<double>(os2->yStrikeoutPosition);
  metrics.thickness = static_cast<double>(os2->yStrikeoutSize);
  return metrics;
}

std::optional<SubSuperMetrics> TextBackendFull::subSuperMetrics(FontHandle font) const {
  hb_font_t* hbFont = getOrCreateHbFont(font);
  if (!hbFont) {
    return std::nullopt;
  }

  FT_Face ftFace = hb_ft_font_get_ft_face(hbFont);
  if (!ftFace) {
    return std::nullopt;
  }

  auto* os2 = static_cast<TT_OS2*>(FT_Get_Sfnt_Table(ftFace, FT_SFNT_OS2));
  if (!os2) {
    return std::nullopt;
  }

  SubSuperMetrics metrics;
  metrics.subscriptYOffset = os2->ySubscriptYOffset;
  metrics.superscriptYOffset = os2->ySuperscriptYOffset;
  return metrics;
}

// ---------------------------------------------------------------------------
// Glyph outline
// ---------------------------------------------------------------------------

namespace {

/// Current normalized 16.16 coordinates of a face, one for each `fvar` axis.
std::optional<std::vector<std::int32_t>> NormalizedCoordinates(const FontManager& manager,
                                                               FontHandle font, FT_Face face) {
  const auto fvar = manager.sfntTable(font, "fvar");
  if (!fvar || fvar->size() < 10) {
    return std::nullopt;
  }
  std::vector<FT_Fixed> normalized(static_cast<uint16_t>(ReadInt16Be(*fvar, 8)));
  if (FT_Get_Var_Blend_Coordinates(face, static_cast<FT_UInt>(normalized.size()),
                                   normalized.data()) != 0) {
    return std::nullopt;
  }
  return std::vector<std::int32_t>(normalized.begin(), normalized.end());
}

/// Emboldens the loaded outline by 3% of the text size, at most 64 pixels, in face units.
void EmboldenOutline(FT_Face face, float fontSizePx, double pixelScale) {
  const double strengthPx = std::clamp(static_cast<double>(fontSizePx) * 0.03, 0.0, 64.0);
  FT_Outline_Embolden(&face->glyph->outline, static_cast<FT_Pos>(strengthPx / pixelScale));
}

}  // namespace

std::optional<FontManager::GlyphOutlineComplexity> TextBackendFull::glyphLoadComplexity(
    FontHandle font, HbFontEntry& entry, int glyphIndex,
    const FontVariationSettings& variations) const {
  auto base = fontManager_.glyphOutlineComplexity(font, glyphIndex);
  if (!base || !entry.blended || !fontManager_.sfntTable(font, "gvar")) {
    return base;
  }
  auto coordinates = NormalizedCoordinates(fontManager_, font, entry.ftFace);
  if (!coordinates) {
    return std::nullopt;
  }
  entry.selectComplexities(std::move(*coordinates), variations);
  const auto [found, inserted] = entry.loadComplexities.try_emplace(glyphIndex);
  if (!inserted) {
    return found->second;
  }
  const auto work =
      VariableGlyphLoadWork(fontManager_, font, glyphIndex, entry.loadComplexityCoordinates,
                            entry.variations.glyphMetricSteps);
  if (work && base->work <= fonts::kMaximumGlyphOutlineWork &&
      *work <= fonts::kMaximumGlyphOutlineWork - base->work) {
    base->work += *work;
    found->second = base;
  }
  return found->second;
}

std::function<std::optional<FontManager::GlyphOutlineComplexity>(int)>
TextBackendFull::variableLoadComplexity(FontHandle font, HbFontEntry& entry,
                                        const FontVariationSettings& variations) const {
  if (fontManager_.isTrustedFont(font) || !entry.blended || !fontManager_.sfntTable(font, "gvar")) {
    return nullptr;
  }
  return [this, font, &entry, &variations](int glyphIndex) {
    return glyphLoadComplexity(font, entry, glyphIndex, variations);
  };
}

bool TextBackendFull::admitGlyphLoad(FontHandle font, HbFontEntry& entry, int glyphIndex,
                                     const FontVariationSettings& variations) const {
  if (fontManager_.isTrustedFont(font) || !entry.blended) {
    return true;
  }
  if (!glyphLoadComplexity(font, entry, glyphIndex, variations)) {
    return false;
  }
  ++variableGlyphLoads_;
  return true;
}

std::optional<FontManager::GlyphOutlineComplexity> TextBackendFull::variableGlyphOutlineComplexity(
    FontHandle font, int glyphIndex, const FontVariationSettings& variations) const {
  HbFontEntry* entry = getOrCreateHbFontEntry(font);
  if (!entry || !FT_HAS_MULTIPLE_MASTERS(entry->ftFace)) {
    return std::nullopt;
  }
  std::optional<FontManager::GlyphOutlineComplexity> complexity;
  const auto found = entry->loadComplexities.find(glyphIndex);
  if (entry->loadComplexityVariations == variations && found != entry->loadComplexities.end()) {
    complexity = found->second;
  } else {
    const VariationGuard variationGuard(entry, &variations);
    complexity = glyphLoadComplexity(font, *entry, glyphIndex, variations);
  }
  if (complexity) {
    // Both this measurement and the outline load may select the instance.
    complexity->work += 2 * VariationGuard::work(*entry, variations);
  }
  return complexity;
}

bool TextBackendFull::appliesControlValueVariationsForTesting(FontHandle font) const {
  const HbFontEntry* entry = getOrCreateHbFontEntry(font);
  FT_ULong length = 0;
  return entry && FT_Load_Sfnt_Table(entry->ftFace, FT_MAKE_TAG('c', 'v', 'a', 'r'), 0, nullptr,
                                     &length) == 0;
}

std::size_t TextBackendFull::coordinateChangesForTesting(FontHandle font) const {
  const auto* entry = registry_.try_get<HbFontEntry>(font.entity());
  return entry ? entry->coordinateChanges : 0;
}

int TextBackendFull::outlineLoadFlags(FontHandle font, bool allowSyntheticOblique) const {
  const auto* entry = registry_.try_get<HbFontEntry>(font.entity());
  const bool suppressOblique = !allowSyntheticOblique && entry && entry->syntheticOblique;
  // An outline load never wants an embedded bitmap strike that happens to match the face size;
  // bitmap-only faces take the separate bitmap glyph path.
  return FreeTypeLoadFlags(fontManager_, font) | FT_LOAD_NO_BITMAP |
         (suppressOblique ? FT_LOAD_IGNORE_TRANSFORM : 0);
}

Path TextBackendFull::glyphOutline(FontHandle font, int glyphIndex, float scale) const {
  return glyphOutline(font, glyphIndex, scale, true);
}

Path TextBackendFull::glyphOutline(FontHandle font, int glyphIndex, float scale,
                                   bool allowSyntheticOblique) const {
  static const FontVariationSettings kDefaultVariations;
  return glyphOutlineWithVariations(font, glyphIndex, scale, allowSyntheticOblique,
                                    kDefaultVariations);
}

Path TextBackendFull::glyphOutlineWithVariations(FontHandle font, int glyphIndex, float scale,
                                                 bool allowSyntheticOblique,
                                                 const FontVariationSettings& variations) const {
  if (!CanDecodeGlyphOutline(fontManager_, font, glyphIndex, scale)) {
    return {};
  }
  HbFontEntry* entry = getOrCreateHbFontEntry(font);
  if (!entry) {
    return {};
  }
  VariationGuard variationGuard(entry, &variations);
  if (!admitGlyphLoad(font, *entry, glyphIndex, variations)) {
    return {};
  }
  hb_font_t* hbFont = entry->font;

  // The `scale` parameter is fontSizePx / upem (same as stbtt_ScaleForMappingEmToPixels).
  // Convert back to fontSizePx for FreeType.
  const unsigned int upem = hb_face_get_upem(hb_font_get_face(hbFont));
  const std::optional<float> fontSizePx = CheckedFontSizePx(scale, upem);
  if (!fontSizePx.has_value()) {
    return {};
  }

  // Get the FreeType face and set it to the correct size.
  FT_Face ftFace = hb_ft_font_get_ft_face(hbFont);
  if (!SetScalableFaceSize(hbFont, ftFace, *fontSizePx)) {
    return {};
  }

  // Use NO_HINTING to match the HarfBuzz font configuration (set in getOrCreateHbFont).
  // Hinted outlines differ from unhinted metrics, causing shape/position mismatches
  // especially for composite glyphs (precomposed accented characters like e).
  if (FT_Load_Glyph(ftFace, static_cast<FT_UInt>(glyphIndex),
                    outlineLoadFlags(font, allowSyntheticOblique)) != 0) {
    return {};
  }

  if (ftFace->glyph->format != FT_GLYPH_FORMAT_OUTLINE) {
    return {};
  }
  // FreeType outline coordinates are in 26.6 fixed-point pixels at the face size; these scales
  // convert them to pixels at the requested size.
  const double ftScaleX = pixelScaleForFaceSize(hbFont, ftFace, *fontSizePx, true);
  const double ftScaleY = pixelScaleForFaceSize(hbFont, ftFace, *fontSizePx, false);
  if (entry->syntheticBold) {
    EmboldenOutline(ftFace, *fontSizePx, ftScaleX);
  }

  // Decompose the outline into a Path via PathBuilder.
  PathBuilder builder;

  FT_Outline_Funcs funcs{};
  struct FtCtx {
    PathBuilder* builder;
    double scaleX;
    double scaleY;
    double curX = 0.0;
    double curY = 0.0;
    bool contourOpen = false;
  };
  FtCtx ctx{&builder, ftScaleX, ftScaleY};

  funcs.move_to = [](const FT_Vector* to, void* user) -> int {
    auto* c = static_cast<FtCtx*>(user);
    if (c->contourOpen) {
      c->builder->closePath();
    }
    const double x = static_cast<double>(to->x) * c->scaleX;
    const double y = -static_cast<double>(to->y) * c->scaleY;
    c->builder->moveTo(Vector2d(x, y));
    c->curX = x;
    c->curY = y;
    c->contourOpen = true;
    return 0;
  };
  funcs.line_to = [](const FT_Vector* to, void* user) -> int {
    auto* c = static_cast<FtCtx*>(user);
    const double x = static_cast<double>(to->x) * c->scaleX;
    const double y = -static_cast<double>(to->y) * c->scaleY;
    c->builder->lineTo(Vector2d(x, y));
    c->curX = x;
    c->curY = y;
    return 0;
  };
  funcs.conic_to = [](const FT_Vector* ctrl, const FT_Vector* to, void* user) -> int {
    auto* c = static_cast<FtCtx*>(user);
    const double cx = static_cast<double>(ctrl->x) * c->scaleX;
    const double cy = -static_cast<double>(ctrl->y) * c->scaleY;
    const double ex = static_cast<double>(to->x) * c->scaleX;
    const double ey = -static_cast<double>(to->y) * c->scaleY;
    // Use native quadratic curve instead of elevating to cubic.
    c->builder->quadTo(Vector2d(cx, cy), Vector2d(ex, ey));
    c->curX = ex;
    c->curY = ey;
    return 0;
  };
  funcs.cubic_to = [](const FT_Vector* ctrl1, const FT_Vector* ctrl2, const FT_Vector* to,
                      void* user) -> int {
    auto* c = static_cast<FtCtx*>(user);
    const double ex = static_cast<double>(to->x) * c->scaleX;
    const double ey = -static_cast<double>(to->y) * c->scaleY;
    c->builder->curveTo(Vector2d(static_cast<double>(ctrl1->x) * c->scaleX,
                                 -static_cast<double>(ctrl1->y) * c->scaleY),
                        Vector2d(static_cast<double>(ctrl2->x) * c->scaleX,
                                 -static_cast<double>(ctrl2->y) * c->scaleY),
                        Vector2d(ex, ey));
    c->curX = ex;
    c->curY = ey;
    return 0;
  };

  FT_Outline_Decompose(&ftFace->glyph->outline, &funcs, &ctx);

  if (ctx.contourOpen) {
    builder.closePath();
  }

  return builder.build();
}

// ---------------------------------------------------------------------------
// Bitmap-only / bitmap glyph
// ---------------------------------------------------------------------------

bool TextBackendFull::isBitmapOnly(FontHandle font) const {
  // FreeType may decompress embedded PNG bitmap strikes while loading a glyph, before Donner can
  // inspect the decoded dimensions. Only application-controlled fonts may enter that decoder path.
  return fontManager_.isTrustedFont(font) && fontManager_.isValidatedFont(font) &&
         !HasCachedOutlineTables(fontManager_, font);
}

namespace {

/// Select a checked strike candidate without passing an absent index to FreeType.
std::optional<int> SelectBitmapStrike(FT_Face face, std::optional<int> index) {
  if (!index || FT_Select_Size(face, *index) != 0) {
    return std::nullopt;
  }
  return index;
}

/// Bitmap decoding remains restricted to trusted fonts and finite positive scales.
bool CanDecodeBitmapGlyph(const FontManager& manager, FontHandle font, int glyphIndex,
                          float scale) {
  return manager.isTrustedFont(font) && glyphIndex >= 0 && std::isfinite(scale) && scale > 0.0f;
}

std::optional<int> SelectBestBitmapStrike(FT_Face face) {
  // Outline and COLR faces without a fixed strike must stay on the vector path. Asking
  // FreeType to load an arbitrary color glyph can invoke its vector paint machinery here.
  if (face->num_fixed_sizes <= 0) {
    return std::nullopt;
  }
  constexpr int kMaximumBitmapStrikes = 256;
  if (!face->available_sizes || face->num_fixed_sizes > kMaximumBitmapStrikes) {
    return std::nullopt;
  }

  std::optional<int> bestIndex;
  FT_Short bestHeight = 0;
  constexpr FT_Pos kMaximumPpem = static_cast<FT_Pos>(details::kMaximumBitmapGlyphDimension) * 64;
  for (int i = 0; i < face->num_fixed_sizes; ++i) {
    const FT_Bitmap_Size& size = face->available_sizes[i];
    if (size.width <= 0 || size.height <= 0 ||
        size.width > static_cast<FT_Short>(details::kMaximumBitmapGlyphDimension) ||
        size.height > static_cast<FT_Short>(details::kMaximumBitmapGlyphDimension) ||
        size.x_ppem <= 0 || size.y_ppem <= 0 || size.x_ppem > kMaximumPpem ||
        size.y_ppem > kMaximumPpem) {
      continue;
    }
    if (!bestIndex || size.height > bestHeight) {
      bestHeight = size.height;
      bestIndex = i;
    }
  }
  return SelectBitmapStrike(face, bestIndex);
}

std::optional<std::size_t> LoadBitmapMetrics(FT_Face face, int glyphIndex) {
  constexpr FT_Int32 kMetricsFlags =
      FT_LOAD_COLOR | FT_LOAD_SBITS_ONLY | FT_LOAD_BITMAP_METRICS_ONLY;
  if (FT_Load_Glyph(face, static_cast<FT_UInt>(glyphIndex), kMetricsFlags) != 0 ||
      face->glyph->format != FT_GLYPH_FORMAT_BITMAP ||
      face->glyph->bitmap.pixel_mode != FT_PIXEL_MODE_BGRA) {
    return std::nullopt;
  }
  return details::ValidatedBgraOutputBytes(face->glyph->bitmap.width, face->glyph->bitmap.rows);
}

std::optional<details::BgraBitmapLayout> LoadValidatedBitmap(FT_Face face, int glyphIndex) {
  if (FT_Load_Glyph(face, static_cast<FT_UInt>(glyphIndex), FT_LOAD_COLOR | FT_LOAD_SBITS_ONLY) !=
          0 ||
      face->glyph->format != FT_GLYPH_FORMAT_BITMAP) {
    return std::nullopt;
  }
  const FT_Bitmap& bitmap = face->glyph->bitmap;
  if (bitmap.width == 0 || bitmap.rows == 0 || bitmap.pixel_mode != FT_PIXEL_MODE_BGRA) {
    return std::nullopt;
  }
  return details::ValidateBgraBitmapLayout(bitmap.width, bitmap.rows, bitmap.pitch, bitmap.buffer);
}

std::optional<double> BitmapPixelScale(hb_font_t* hbFont, FT_Face face, float requestedScale) {
  if (!face->size) {
    return std::nullopt;
  }
  const unsigned int unitsPerEm = hb_face_get_upem(hb_font_get_face(hbFont));
  const double fontSizePx = static_cast<double>(requestedScale) * static_cast<double>(unitsPerEm);
  const double strikePpem = static_cast<double>(face->size->metrics.y_ppem);
  if (!std::isfinite(fontSizePx) || fontSizePx <= 0.0 || !std::isfinite(strikePpem) ||
      strikePpem <= 0.0) {
    return std::nullopt;
  }
  return fontSizePx / strikePpem;
}

}  // namespace

std::optional<TextBackend::BitmapGlyphMetrics> TextBackendFull::bitmapGlyphMetrics(
    FontHandle font, int glyphIndex, float requestedScale) const {
  if (const auto sbix = SbixGlyphMetrics(fontManager_, font, glyphIndex, requestedScale)) {
    return sbix;
  }
  if (const auto cbdt = CbdtGlyphMetrics(fontManager_, font, glyphIndex, requestedScale)) {
    return cbdt;
  }
  if (!CanDecodeBitmapGlyph(fontManager_, font, glyphIndex, requestedScale)) {
    return std::nullopt;
  }
  hb_font_t* hbFont = getOrCreateHbFont(font);
  const auto* entry = registry_.try_get<HbFontEntry>(font.entity());
  if (!hbFont || !entry || !entry->ftFace) {
    return std::nullopt;
  }
  FT_Face face = entry->ftFace;
  const auto strikeIndex = SelectBestBitmapStrike(face);
  if (!strikeIndex) {
    return std::nullopt;
  }
  const auto rgbaBytes = LoadBitmapMetrics(face, glyphIndex);
  const auto pixelScale = BitmapPixelScale(hbFont, face, requestedScale);
  if (!rgbaBytes || !pixelScale) {
    return std::nullopt;
  }
  return BitmapGlyphMetrics{.font = font,
                            .glyphIndex = glyphIndex,
                            .selectedStrikeIndex = *strikeIndex,
                            .width = static_cast<int>(face->glyph->bitmap.width),
                            .height = static_cast<int>(face->glyph->bitmap.rows),
                            .rgbaBytes = *rgbaBytes,
                            .bearingX = static_cast<double>(face->glyph->bitmap_left) * *pixelScale,
                            .bearingY = static_cast<double>(face->glyph->bitmap_top) * *pixelScale,
                            .scale = *pixelScale,
                            .requestedScale = requestedScale};
}

std::optional<TextBackend::BitmapGlyph> TextBackendFull::decodeBitmapGlyph(
    const BitmapGlyphMetrics& metrics) const {
  const auto* entry = registry_.try_get<HbFontEntry>(metrics.font.entity());
  if (!entry || !entry->ftFace) {
    return std::nullopt;
  }
  const auto layout = LoadValidatedBitmap(entry->ftFace, metrics.glyphIndex);
  if (!layout || layout->width != metrics.width || layout->height != metrics.height ||
      layout->rgbaBytes != metrics.rgbaBytes) {
    return std::nullopt;
  }
  BitmapGlyph result;
  result.rgbaPixels =
      details::ConvertValidatedBgraToRgba(entry->ftFace->glyph->bitmap.buffer, *layout);
  result.width = metrics.width;
  result.height = metrics.height;
  result.bearingX = metrics.bearingX;
  result.bearingY = metrics.bearingY;
  result.scale = metrics.scale;
  return result;
}

std::optional<TextBackend::BitmapGlyph> TextBackendFull::bitmapGlyph(FontHandle font,
                                                                     int glyphIndex,
                                                                     float scale) const {
  const auto metrics = bitmapGlyphMetrics(font, glyphIndex, scale);
  return metrics ? bitmapGlyph(font, glyphIndex, scale, *metrics, metrics->rgbaBytes)
                 : std::nullopt;
}

std::optional<TextBackend::BitmapGlyph> TextBackendFull::bitmapGlyph(
    FontHandle font, int glyphIndex, float scale, const BitmapGlyphMetrics& admitted,
    std::size_t maximumRgbaBytes) const {
  if (const auto sbix = SbixGlyphMetrics(fontManager_, font, glyphIndex, scale)) {
    return *sbix == admitted && sbix->rgbaBytes <= maximumRgbaBytes
               ? DecodeSbixGlyph(fontManager_, font, glyphIndex, scale, admitted, maximumRgbaBytes)
               : std::nullopt;
  }
  if (const auto cbdt = CbdtGlyphMetrics(fontManager_, font, glyphIndex, scale)) {
    return *cbdt == admitted && cbdt->rgbaBytes <= maximumRgbaBytes
               ? DecodeCbdtGlyph(fontManager_, font, glyphIndex, scale, admitted, maximumRgbaBytes)
               : std::nullopt;
  }
  const auto current = bitmapGlyphMetrics(font, glyphIndex, scale);
  if (!current || *current != admitted || current->rgbaBytes > maximumRgbaBytes) {
    return std::nullopt;
  }
  return decodeBitmapGlyph(*current);
}

// ---------------------------------------------------------------------------
// Capability queries
// ---------------------------------------------------------------------------

bool TextBackendFull::isCursive(uint32_t codepoint) const {
  return isCursiveScript(codepoint);
}

uint32_t TextBackendFull::singleConcreteScript(std::string_view text) const {
  hb_unicode_funcs_t* ufuncs = hb_unicode_funcs_get_default();
  uint32_t detected = kNeutralScript;
  for (size_t position = 0; position < text.size();) {
    const auto [cp, length] = Utf8::NextCodepoint(text.substr(position));
    position += static_cast<size_t>(std::max<std::ptrdiff_t>(length, 1));
    const hb_script_t script = hb_unicode_script(ufuncs, cp);
    if (script == HB_SCRIPT_COMMON || script == HB_SCRIPT_INHERITED ||
        script == HB_SCRIPT_UNKNOWN || script == HB_SCRIPT_INVALID) {
      continue;
    }
    const uint32_t tag = static_cast<uint32_t>(script);
    if (detected == kNeutralScript) {
      detected = tag;
    } else if (detected != tag) {
      return kMixedScripts;
    }
  }
  return detected;
}

namespace {

bool HasRunSmallCaps(hb_font_t* font, hb_script_t script, hb_language_t language) {
  if (!font) {
    return false;
  }
  std::array<hb_tag_t, HB_OT_MAX_TAGS_PER_SCRIPT> scripts{};
  std::array<hb_tag_t, HB_OT_MAX_TAGS_PER_LANGUAGE> languages{};
  unsigned scriptCount = scripts.size();
  unsigned languageCount = languages.size();
  hb_ot_tags_from_script_and_language(script, language, &scriptCount, scripts.data(),
                                      &languageCount, languages.data());
  hb_face_t* face = hb_font_get_face(font);
  unsigned scriptIndex = HB_OT_LAYOUT_NO_SCRIPT_INDEX;
  hb_ot_layout_table_select_script(face, HB_OT_TAG_GSUB, scriptCount, scripts.data(), &scriptIndex,
                                   nullptr);
  if (scriptIndex == HB_OT_LAYOUT_NO_SCRIPT_INDEX) {
    return false;
  }
  unsigned languageIndex = HB_OT_LAYOUT_DEFAULT_LANGUAGE_INDEX;
  hb_ot_layout_script_select_language(face, HB_OT_TAG_GSUB, scriptIndex, languageCount,
                                      languages.data(), &languageIndex);
  constexpr hb_tag_t kSmallCaps = HB_TAG('s', 'm', 'c', 'p');
  hb_tag_t required = HB_TAG_NONE;
  hb_ot_layout_language_get_required_feature(face, HB_OT_TAG_GSUB, scriptIndex, languageIndex,
                                             nullptr, &required);
  return required == kSmallCaps ||
         hb_ot_layout_language_find_feature(face, HB_OT_TAG_GSUB, scriptIndex, languageIndex,
                                            kSmallCaps, nullptr);
}

hb_language_t RunLanguage(hb_font_t* font, hb_script_t script, hb_language_t fallback,
                          const TextBackend::ShapingContext* context) {
  if (!font || !context || context->openTypeLanguageTags.front() == 0) {
    return fallback;
  }
  std::array<hb_tag_t, HB_OT_MAX_TAGS_PER_SCRIPT> scripts{};
  unsigned scriptCount = scripts.size();
  hb_ot_tags_from_script_and_language(script, HB_LANGUAGE_INVALID, &scriptCount, scripts.data(),
                                      nullptr, nullptr);
  hb_face_t* face = hb_font_get_face(font);
  unsigned scriptIndex = HB_OT_LAYOUT_NO_SCRIPT_INDEX;
  hb_ot_layout_table_select_script(face, HB_OT_TAG_GSUB, scriptCount, scripts.data(), &scriptIndex,
                                   nullptr);
  unsigned index = HB_OT_LAYOUT_DEFAULT_LANGUAGE_INDEX;
  const auto& tags = context->openTypeLanguageTags;
  const unsigned count =
      static_cast<unsigned>(std::find(tags.begin(), tags.end(), 0) - tags.begin());
  if (!hb_ot_layout_script_select_language(face, HB_OT_TAG_GSUB, scriptIndex, count, tags.data(),
                                           &index)) {
    return HB_LANGUAGE_INVALID;
  }
  unsigned one = 1;
  hb_tag_t selected = HB_TAG_NONE;
  hb_ot_layout_script_get_language_tags(face, HB_OT_TAG_GSUB, scriptIndex, index, &one, &selected);

  // HarfBuzz interprets this private language form as one exact OpenType tag. Values come only
  // from the finite generated registry, so authored strings never enter HarfBuzz's intern table.
  constexpr std::string_view kHex = "0123456789abcdef";
  char exact[] = "x-hbot-00000000";
  for (size_t nibble = 0; nibble < 8; ++nibble) {
    exact[7 + nibble] = kHex[(selected >> ((7 - nibble) * 4)) & 0xf];
  }
  return hb_language_from_string(exact, sizeof(exact) - 1);
}

}  // namespace

bool TextBackendFull::hasSmallCapsFeature(FontHandle font) const {
  return HasRunSmallCaps(getOrCreateHbFont(font), HB_SCRIPT_LATIN, HB_LANGUAGE_INVALID);
}

// ---------------------------------------------------------------------------
// Shaping
// ---------------------------------------------------------------------------

TextBackend::ShapedRun TextBackendFull::shapeRun(FontHandle font, float fontSizePx,
                                                 std::string_view spanText, size_t byteOffset,
                                                 size_t byteLength, bool isVertical,
                                                 FontVariant fontVariant,
                                                 bool forceLogicalOrder) const {
  return shapeRunImpl(font, fontSizePx, spanText, byteOffset, byteLength, isVertical,
                      TextOrientation::Mixed, fontVariant, true, forceLogicalOrder);
}

TextBackend::ShapedRun TextBackendFull::shapeRun(FontHandle font, float fontSizePx,
                                                 std::string_view spanText, size_t byteOffset,
                                                 size_t byteLength, bool isVertical,
                                                 TextOrientation textOrientation,
                                                 FontVariant fontVariant,
                                                 bool forceLogicalOrder) const {
  return shapeRunImpl(font, fontSizePx, spanText, byteOffset, byteLength, isVertical,
                      textOrientation, fontVariant, true, forceLogicalOrder);
}

TextBackend::ShapedRun TextBackendFull::shapeRunNoKerning(FontHandle font, float fontSizePx,
                                                          std::string_view spanText,
                                                          size_t byteOffset, size_t byteLength,
                                                          bool isVertical, FontVariant fontVariant,
                                                          bool forceLogicalOrder) const {
  return shapeRunImpl(font, fontSizePx, spanText, byteOffset, byteLength, isVertical,
                      TextOrientation::Mixed, fontVariant, false, forceLogicalOrder);
}

TextBackend::ShapedRun TextBackendFull::shapeRunNoKerning(
    FontHandle font, float fontSizePx, std::string_view spanText, size_t byteOffset,
    size_t byteLength, bool isVertical, TextOrientation textOrientation, FontVariant fontVariant,
    bool forceLogicalOrder) const {
  return shapeRunImpl(font, fontSizePx, spanText, byteOffset, byteLength, isVertical,
                      textOrientation, fontVariant, false, forceLogicalOrder);
}

TextBackend::ShapedRun TextBackendFull::shapeRunInContext(
    FontHandle font, float fontSizePx, std::string_view spanText, const ShapingContext& context,
    size_t byteOffset, size_t byteLength, bool isVertical, TextOrientation textOrientation,
    FontVariant fontVariant, bool kerning) const {
  return shapeRunImpl(font, fontSizePx, spanText, byteOffset, byteLength, isVertical,
                      textOrientation, fontVariant, kerning, false, &context);
}

TextBackend::ShapedRun TextBackendFull::shapeRunWithVariations(
    FontHandle font, float fontSizePx, std::string_view spanText, size_t byteOffset,
    size_t byteLength, bool isVertical, TextOrientation textOrientation, FontVariant fontVariant,
    bool forceLogicalOrder, const VariationRequest& variations) const {
  return shapeRunImpl(font, fontSizePx, spanText, byteOffset, byteLength, isVertical,
                      textOrientation, fontVariant, true, forceLogicalOrder, nullptr, &variations);
}

TextBackend::ShapedRun TextBackendFull::shapeRunNoKerningWithVariations(
    FontHandle font, float fontSizePx, std::string_view spanText, size_t byteOffset,
    size_t byteLength, bool isVertical, TextOrientation textOrientation, FontVariant fontVariant,
    bool forceLogicalOrder, const VariationRequest& variations) const {
  return shapeRunImpl(font, fontSizePx, spanText, byteOffset, byteLength, isVertical,
                      textOrientation, fontVariant, false, forceLogicalOrder, nullptr, &variations);
}

TextBackend::ShapedRun TextBackendFull::shapeRunInContextWithVariations(
    FontHandle font, float fontSizePx, std::string_view spanText, const ShapingContext& context,
    size_t byteOffset, size_t byteLength, bool isVertical, TextOrientation textOrientation,
    FontVariant fontVariant, bool kerning, const VariationRequest& variations) const {
  return shapeRunImpl(font, fontSizePx, spanText, byteOffset, byteLength, isVertical,
                      textOrientation, fontVariant, kerning, false, &context, &variations);
}

namespace {

struct RunScriptProperties {
  bool vertical;
  hb_direction_t direction;
  hb_script_t script;
  hb_language_t language;
};

/// Detects the direction, script, and language used by every subrange of one run.
RunScriptProperties DetectRunScript(const char* chunkData, size_t byteLength, bool isVertical,
                                    TextOrientation textOrientation) {
  const int chunkLen = static_cast<int>(byteLength);
  bool useVerticalShaping = false;
  if (isVertical && textOrientation == TextOrientation::Upright) {
    useVerticalShaping = true;
  } else if (isVertical && textOrientation == TextOrientation::Mixed) {
    for (size_t i = 0; i < byteLength;) {
      const uint32_t cp = decodeCodepointAt(std::string_view(chunkData, byteLength), i);
      if (cp >= 0x2E80) {
        useVerticalShaping = true;
        break;
      }

      const auto byte = static_cast<uint8_t>(chunkData[i]);
      if (byte >= 0xF0) {
        i += 4;
      } else if (byte >= 0xE0) {
        i += 3;
      } else if (byte >= 0xC0) {
        i += 2;
      } else {
        i += 1;
      }
    }
  }

  hb_buffer_t* detectBuf = hb_buffer_create();
  hb_buffer_add_utf8(detectBuf, chunkData, chunkLen, 0, chunkLen);
  if (useVerticalShaping) {
    hb_buffer_set_direction(detectBuf, HB_DIRECTION_TTB);
  }
  hb_buffer_guess_segment_properties(detectBuf);
  const hb_direction_t detectedDirection = hb_buffer_get_direction(detectBuf);
  const hb_script_t detectedScript = hb_buffer_get_script(detectBuf);
  const hb_language_t detectedLanguage = hb_buffer_get_language(detectBuf);
  hb_buffer_destroy(detectBuf);

  return {useVerticalShaping, detectedDirection, detectedScript, detectedLanguage};
}

/// Detects the context's shaping properties on first use and reuses them for its other ranges.
RunScriptProperties DetectContextScript(std::string_view spanText,
                                        const TextBackend::ShapingContext& context, bool isVertical,
                                        TextOrientation textOrientation,
                                        std::size_t& detectedContextBytes) {
  auto& detected = context.detected;
  if (!detected.valid) {
    detectedContextBytes += context.byteLength;
    const RunScriptProperties properties = DetectRunScript(
        spanText.data() + context.byteOffset, context.byteLength, isVertical, textOrientation);
    detected = {true, properties.vertical, static_cast<uint32_t>(properties.direction),
                static_cast<uint32_t>(properties.script), properties.language};
  }
  return {detected.vertical, static_cast<hb_direction_t>(detected.direction),
          static_cast<hb_script_t>(detected.script), static_cast<hb_language_t>(detected.language)};
}

/// Whether \p text contains a decimal digit.
bool ContainsDecimalDigit(std::string_view text) {
  hb_unicode_funcs_t* unicode = hb_unicode_funcs_get_default();
  for (size_t position = 0; position < text.size();) {
    const auto [codepoint, length] = Utf8::NextCodepoint(text.substr(position));
    position += static_cast<size_t>(std::max(length, 1));
    if (hb_unicode_general_category(unicode, static_cast<hb_codepoint_t>(codepoint)) ==
        HB_UNICODE_GENERAL_CATEGORY_DECIMAL_NUMBER) {
      return true;
    }
  }
  return false;
}

/**
 * Detects the shaping properties of one range of a context, by the rules documented on
 * \ref TextBackend::shapeRunInContext.
 */
RunScriptProperties DetectRangeScriptInContext(std::string_view spanText,
                                               const TextBackend::ShapingContext& context,
                                               size_t byteOffset, size_t byteLength,
                                               bool isVertical, TextOrientation textOrientation,
                                               std::size_t& detectedContextBytes) {
  const RunScriptProperties contextProperties =
      DetectContextScript(spanText, context, isVertical, textOrientation, detectedContextBytes);
  RunScriptProperties range =
      DetectRunScript(spanText.data() + byteOffset, byteLength, isVertical, textOrientation);
  // Guessing leaves the script invalid when every character is common or inherited.
  if (range.script == HB_SCRIPT_INVALID || range.script == HB_SCRIPT_COMMON ||
      range.script == HB_SCRIPT_INHERITED || range.script == HB_SCRIPT_UNKNOWN) {
    RunScriptProperties neutral = contextProperties;
    if (!neutral.vertical && ContainsDecimalDigit(spanText.substr(byteOffset, byteLength))) {
      neutral.direction = HB_DIRECTION_LTR;
    }
    return neutral;
  }
  if (contextProperties.vertical && !range.vertical && range.direction == HB_DIRECTION_LTR) {
    range.vertical = true;
    range.direction = HB_DIRECTION_TTB;
  }
  return range;
}

/// Detects the shaping properties of a range, in its context when it has one.
RunScriptProperties DetectShapingScript(std::string_view spanText,
                                        const TextBackend::ShapingContext* context,
                                        size_t byteOffset, size_t byteLength, bool isVertical,
                                        TextOrientation textOrientation,
                                        std::size_t& detectedContextBytes) {
  if (context) {
    return DetectRangeScriptInContext(spanText, *context, byteOffset, byteLength, isVertical,
                                      textOrientation, detectedContextBytes);
  }
  return DetectRunScript(spanText.data() + byteOffset, byteLength, isVertical, textOrientation);
}

/**
 * The direction to shape one buffer with. A horizontal single-codepoint buffer without context is
 * shaped left to right regardless of its script: when per-character coordinates split right-to-left
 * text into individual characters, each is shaped independently to avoid right-to-left GPOS
 * adjustments that differ from the connected-text advances. A range shaped in context keeps its
 * detected direction.
 */
hb_direction_t ShapingDirection(hb_direction_t detected, bool verticalShaping,
                                unsigned int bufferLength, bool inContext) {
  if (verticalShaping || bufferLength > 1 || inContext) {
    return detected;
  }
  return HB_DIRECTION_LTR;
}

bool ContextAddsShapingInformation(const TextBackend::ShapingContext& context, size_t rangeLength) {
  return context.byteLength > rangeLength || context.rightToLeft.has_value();
}

hb_direction_t ResolvedShapingDirection(const TextBackend::ShapingContext* context,
                                        hb_direction_t detected, bool vertical,
                                        unsigned int bufferLength, bool inContext) {
  if (context && context->rightToLeft && !vertical) {
    return *context->rightToLeft ? HB_DIRECTION_RTL : HB_DIRECTION_LTR;
  }
  return ShapingDirection(detected, vertical, bufferLength, inContext);
}

/**
 * Adds [\p rangeStart, \p rangeEnd) of \p text, which starts at \p byteOffset of \p spanText, to
 * \p buf. With a context, the context's other characters become the buffer's pre- and
 * post-context.
 *
 * @return The value to add to the buffer's cluster values to make them relative to \p text.
 */
int64_t AddShapingRange(hb_buffer_t* buf, const char* text, size_t rangeStart, size_t rangeEnd,
                        std::string_view spanText, size_t byteOffset,
                        const TextBackend::ShapingContext* context) {
  const int length = static_cast<int>(rangeEnd - rangeStart);
  if (!context) {
    hb_buffer_add_utf8(buf, text + rangeStart, length, 0, length);
    return static_cast<int64_t>(rangeStart);
  }
  const size_t rangeInContext = byteOffset - context->byteOffset;
  hb_buffer_add_utf8(buf, spanText.data() + context->byteOffset,
                     static_cast<int>(context->byteLength),
                     static_cast<unsigned int>(rangeInContext + rangeStart), length);
  return -static_cast<int64_t>(rangeInContext);
}

struct SmallCapsPreparation {
  bool useFeature;
  hb_language_t language;
  std::string text;
  std::vector<bool> smallCapBytes;
};

/// Selects native small caps or prepares the existing ASCII synthesis and byte flags.
SmallCapsPreparation PrepareSmallCaps(hb_font_t* font, const RunScriptProperties& properties,
                                      const TextBackend::ShapingContext* context,
                                      const char* chunkData, size_t byteLength,
                                      FontVariant fontVariant) {
  // With no explicit language, both tiers use the OpenType default language system for small caps.
  // Ordinary shaping keeps the backend's existing detected language.
  const auto fallback =
      fontVariant == FontVariant::SmallCaps ? HB_LANGUAGE_INVALID : properties.language;
  const auto language = fontVariant == FontVariant::SmallCaps
                            ? RunLanguage(font, properties.script, fallback, context)
                            : fallback;
  const bool useSmcpFeature =
      fontVariant == FontVariant::SmallCaps && HasRunSmallCaps(font, properties.script, language);
  std::string smallCapsText;
  std::vector<bool> isSmallCap;

  if (fontVariant == FontVariant::SmallCaps) {
    if (!useSmcpFeature) {
      // Synthesize: convert lowercase to uppercase and track which bytes changed.
      const std::string_view chunk(chunkData, byteLength);
      smallCapsText.reserve(byteLength);
      isSmallCap.resize(byteLength, false);
      for (size_t i = 0; i < byteLength; ++i) {
        char ch = chunk[i];
        if (ch >= 'a' && ch <= 'z') {
          smallCapsText.push_back(ch - 'a' + 'A');
          isSmallCap[i] = true;
        } else {
          smallCapsText.push_back(ch);
        }
      }
    }
  }

  return {useSmcpFeature, language, std::move(smallCapsText), std::move(isSmallCap)};
}

}  // namespace

namespace {

struct ShapedGlyphInfo {
  hb_glyph_info_t info;
  hb_glyph_position_t pos;
  bool isSynthSmallCap;
};

bool UsesSidewaysMetrics(TextOrientation orientation, uint32_t codepoint) {
  return orientation == TextOrientation::Sideways ||
         (orientation == TextOrientation::Mixed && codepoint > 0 && codepoint < 0x2E80);
}

/// Font-scaled horizontal advance of one glyph.
using HorizontalAdvance = std::function<hb_position_t(hb_codepoint_t)>;

/// Converts sideways glyph metrics while retaining upright vertical shaping offsets.
void AdjustVerticalGlyph(TextBackend::ShapedGlyph& glyph, const ShapedGlyphInfo& sg,
                         const HorizontalAdvance& horizontalAdvance, double pixelScaleX,
                         std::string_view spanText, TextOrientation textOrientation) {
  const uint32_t codepoint = decodeCodepointAt(spanText, glyph.cluster);
  const bool sideways = UsesSidewaysMetrics(textOrientation, codepoint);
  if (sideways) {
    glyph.xAdvance = static_cast<double>(horizontalAdvance(sg.info.codepoint)) * pixelScaleX;
    glyph.yAdvance = 0.0;
    glyph.xOffset = 0.0;
    glyph.yOffset = 0.0;
  }
}

/// Converts font-scaled shaping output to document-pixel advances, offsets, and clusters.
TextBackend::ShapedRun ConvertShapedRun(const std::vector<ShapedGlyphInfo>& allGlyphs,
                                        const HorizontalAdvance& horizontalAdvance,
                                        double pixelScaleX, double pixelScaleY,
                                        std::string_view spanText, size_t byteOffset,
                                        bool isVertical, bool useVerticalShaping,
                                        TextOrientation textOrientation, bool forceLogicalOrder) {
  // Convert shaped glyphs to ShapedRun output.
  TextBackend::ShapedRun result;
  result.glyphs.reserve(allGlyphs.size());

  for (const auto& sg : allGlyphs) {
    TextBackend::ShapedGlyph glyph;
    glyph.glyphIndex = static_cast<int>(sg.info.codepoint);
    glyph.xAdvance = static_cast<double>(sg.pos.x_advance) * pixelScaleX;
    glyph.yAdvance = std::abs(static_cast<double>(sg.pos.y_advance) * pixelScaleY);
    glyph.xOffset = static_cast<double>(sg.pos.x_offset) * pixelScaleX;
    glyph.yOffset = -static_cast<double>(sg.pos.y_offset) * pixelScaleY;
    glyph.xKern = 0;  // Kerning is baked into advances by GPOS.
    glyph.yKern = 0;
    glyph.cluster = sg.info.cluster + static_cast<uint32_t>(byteOffset);
    glyph.fontSizeScale = sg.isSynthSmallCap ? kSmallCapScale : 1.0f;

    if (isVertical && useVerticalShaping) {
      AdjustVerticalGlyph(glyph, sg, horizontalAdvance, pixelScaleX, spanText, textOrientation);
    }

    result.glyphs.push_back(glyph);
  }

  // When forceLogicalOrder is set, sort glyphs by cluster (DOM order).
  // HarfBuzz outputs RTL glyphs in visual order (reversed). Sorting to DOM order
  // allows the engine to process per-character positioning in source text order.
  if (forceLogicalOrder && result.glyphs.size() > 1) {
    std::sort(result.glyphs.begin(), result.glyphs.end(),
              [](const TextBackend::ShapedGlyph& a, const TextBackend::ShapedGlyph& b) {
                return a.cluster < b.cluster;
              });
  }

  return result;
}

}  // namespace

namespace {

/// Advances over a single UTF-8 codepoint using the shaping loop's existing byte classification.
size_t NextShapingByte(const char* text, size_t offset) {
  const auto byte = static_cast<uint8_t>(text[offset]);
  if (byte >= 0xF0) {
    return offset + 4;
  }
  if (byte >= 0xE0) {
    return offset + 3;
  }
  if (byte >= 0xC0) {
    return offset + 2;
  }
  return offset + 1;
}

/// Shapes native small caps or the existing synthesized subranges at their original sizes.
template <typename ShapeRange>
bool ShapeVariantRanges(FT_Face ftFace, hb_font_t* hbFont, float fontSizePx, const char* chunkData,
                        size_t byteLength, const SmallCapsPreparation& smallCaps,
                        hb_feature_t* features, unsigned int numFeatures, ShapeRange&& shapeRange) {
  const bool useSmcpFeature = smallCaps.useFeature;
  const auto& isSmallCap = smallCaps.smallCapBytes;
  const char* shapeText = smallCaps.text.empty() ? chunkData : smallCaps.text.data();
  if (useSmcpFeature) {
    shapeRange(chunkData, 0, byteLength, false, features, numFeatures);
  } else if (!isSmallCap.empty()) {
    // Synthesized small-caps: split into sub-runs at small-cap boundaries
    // and shape each at the appropriate font size.
    size_t bi = 0;
    while (bi < byteLength) {
      const bool sc = bi < isSmallCap.size() && isSmallCap[bi];
      const size_t subStart = bi;
      while (bi < byteLength && (bi < isSmallCap.size() && isSmallCap[bi]) == sc) {
        bi = NextShapingByte(shapeText, bi);
      }

      if (sc) {
        // Shape small-cap sub-run at reduced font size.
        if (!SetScalableFaceSize(hbFont, ftFace, fontSizePx * kSmallCapScale, fontSizePx)) {
          return false;
        }

        shapeRange(shapeText, subStart, bi, true, features, numFeatures);

        // Restore full font size.
        if (!SetScalableFaceSize(hbFont, ftFace, fontSizePx)) {
          return false;
        }
      } else {
        shapeRange(shapeText, subStart, bi, false, features, numFeatures);
      }
    }
  } else {
    shapeRange(chunkData, 0, byteLength, false, features, numFeatures);
  }
  return true;
}

}  // namespace

namespace {

/// Requested instance and allowances of one shaping or kerning call.
struct VariationCall {
  /// @param request Coordinates and layout, or null for the face's initial instance.
  /// @param metricWork Allowance to use when the call belongs to no layout.
  VariationCall(const TextBackend::VariationRequest* request,
                TextBackend::ShapingContext::WorkBudget& metricWork)
      : settings(request ? request->settings : initialInstance()),
        measurements(request && request->layout ? *request->layout : ownMeasurements),
        budget(request && request->layout ? request->layout->budget : metricWork) {}
  VariationCall(const VariationCall&) = delete;
  VariationCall& operator=(const VariationCall&) = delete;

  static const FontVariationSettings& initialInstance() {
    static const FontVariationSettings settings;
    return settings;
  }

  TextBackend::VariationWork ownMeasurements;
  const FontVariationSettings& settings;
  TextBackend::VariationWork& measurements;
  TextBackend::ShapingContext::WorkBudget& budget;
};

/// Synchronous callback state borrowed only by a range-local HarfBuzz child font.
struct GlyphMetricAdmission {
  using Metrics = std::array<std::int32_t, 4>;
  enum class Kind : std::uint8_t { HorizontalAdvance, VerticalAdvance, VerticalOrigin, Extents };

  const FontManager& manager;
  FontHandle handle;
  TextBackend::ShapingContext::WorkBudget& work;
  std::size_t& originCalls;
  std::size_t& advanceCalls;
  std::size_t& variableLoads;
  /// Loads of an untrusted face that apply variation data, measured with that data. Empty when the
  /// face applies none.
  std::function<std::optional<FontManager::GlyphOutlineComplexity>(int)> variableComplexity;
  /// Work and measurements of variable loads, shared by a layout when there is one.
  TextBackend::ShapingContext::WorkBudget& variableWork;
  TextBackend::VariationWork& measurements;
  FontVariationSettings appliedVariations;
  std::optional<hb_position_t> synthesizedOrigin = std::nullopt;
  bool bounded = true;
  /// Measurements at the size of the current shaping range.
  TextBackend::VariationWork::Instance* instance = nullptr;

  bool rejected() const { return work.rejected || variableWork.rejected; }

  /// Charges the variation data of the layout tables for \p calls shaping calls and \p glyphs
  /// positioned glyphs.
  bool admitLayoutVariations(std::size_t calls, std::size_t glyphs) {
    const fonts::FontVariationProfile& profile = manager.variationProfile(handle);
    const std::size_t regions = appliedVariations.empty() ? 0 : profile.positionRegions;
    const std::size_t steps = calls * profile.shapingSteps + glyphs * regions;
    return steps == 0 || variableWork.consumeGlyphOutline(0, steps);
  }

  void selectSize(hb_font_t* parent) {
    const FT_Face face = hb_ft_font_get_ft_face(parent);
    if (variableComplexity && face && face->size) {
      instance = &measurements.instance(handle, appliedVariations, face->size->metrics.x_scale);
    }
  }

  bool admit(hb_codepoint_t glyph) {
    if (rejected()) {
      return false;
    }
    if (!bounded) {
      return true;
    }
    const bool representable =
        glyph <= static_cast<hb_codepoint_t>(std::numeric_limits<int>::max());
    if (variableComplexity) {
      const auto complexity =
          representable ? variableComplexity(static_cast<int>(glyph)) : std::nullopt;
      if (!complexity) {
        variableWork.rejected = true;
        return false;
      }
      if (!variableWork.consumeGlyphOutline(complexity->maximumVertices, complexity->work)) {
        return false;
      }
      ++variableLoads;
      return true;
    }
    const auto complexity = representable
                                ? manager.glyphOutlineComplexity(handle, static_cast<int>(glyph))
                                : std::nullopt;
    if (!complexity || complexity->maximumVertices > work.glyphOutlineVertices ||
        complexity->work > work.glyphOutlineWork) {
      work.rejected = true;
      return false;
    }
    work.glyphOutlineVertices -= complexity->maximumVertices;
    work.glyphOutlineWork -= complexity->work;
    return true;
  }

  /// Runs \p load once for each variable glyph and size, or for every call of a static face.
  /// @return The metrics, or nullopt when the glyph was not admitted or did not load.
  template <typename Load>
  std::optional<Metrics> measure(Kind kind, hb_codepoint_t glyph, Load&& load) {
    const std::uint64_t key = (static_cast<std::uint64_t>(kind) << 32u) | glyph;
    if (instance) {
      if (const auto found = instance->metrics.find(key); found != instance->metrics.end()) {
        return found->second;
      }
    }
    Metrics metrics{};
    if (!admit(glyph) || !load(metrics)) {
      return std::nullopt;
    }
    if (instance) {
      instance->metrics.emplace(key, metrics);
    }
    return metrics;
  }

  /// Charges a glyph load even when FreeType can read the advance from `HVAR` alone.
  hb_position_t horizontalAdvance(hb_font_t* parent, hb_codepoint_t glyph) {
    if (!variableComplexity) {
      return hb_font_get_glyph_h_advance(parent, glyph);
    }
    const auto metrics = measure(Kind::HorizontalAdvance, glyph, [&](Metrics& result) {
      result[0] = hb_font_get_glyph_h_advance(parent, glyph);
      return true;
    });
    return metrics ? (*metrics)[0] : 0;
  }
};

hb_bool_t BoundedVerticalOrigin(hb_font_t* font, void* data, hb_codepoint_t glyph, hb_position_t* x,
                                hb_position_t* y, void*) {
  auto& admission = *static_cast<GlyphMetricAdmission*>(data);
  *x = *y = 0;
  const auto origin = admission.measure(
      GlyphMetricAdmission::Kind::VerticalOrigin, glyph,
      [&](GlyphMetricAdmission::Metrics& result) {
        admission.originCalls += admission.bounded;
        if (!hb_font_get_glyph_v_origin(hb_font_get_parent(font), glyph, &result[0], &result[1])) {
          admission.work.rejected = true;
          return false;
        }
        return true;
      });
  if (origin) {
    *x = (*origin)[0];
    *y = admission.synthesizedOrigin.value_or((*origin)[1]);
  }
  // Success suppresses HarfBuzz's outline-extents fallback; the entire result is rejected later.
  return true;
}

hb_position_t BoundedVerticalAdvance(hb_font_t* font, void* data, hb_codepoint_t glyph, void*) {
  auto& admission = *static_cast<GlyphMetricAdmission*>(data);
  const auto advance =
      admission.measure(GlyphMetricAdmission::Kind::VerticalAdvance, glyph,
                        [&](GlyphMetricAdmission::Metrics& result) {
                          admission.advanceCalls += admission.bounded;
                          result[0] = hb_font_get_glyph_v_advance(hb_font_get_parent(font), glyph);
                          return true;
                        });
  return advance ? (*advance)[0] : 0;
}

hb_position_t BoundedHorizontalAdvance(hb_font_t* font, void* data, hb_codepoint_t glyph, void*) {
  return static_cast<GlyphMetricAdmission*>(data)->horizontalAdvance(hb_font_get_parent(font),
                                                                     glyph);
}

hb_bool_t BoundedExtents(hb_font_t* font, void* data, hb_codepoint_t glyph,
                         hb_glyph_extents_t* extents, void*) {
  auto& admission = *static_cast<GlyphMetricAdmission*>(data);
  const auto box = admission.measure(
      GlyphMetricAdmission::Kind::Extents, glyph, [&](GlyphMetricAdmission::Metrics& result) {
        hb_glyph_extents_t loaded{};
        const bool success = hb_font_get_glyph_extents(hb_font_get_parent(font), glyph, &loaded);
        result = {loaded.x_bearing, loaded.y_bearing, loaded.width, loaded.height};
        return success;
      });
  *extents = {};
  if (box) {
    *extents = {(*box)[0], (*box)[1], (*box)[2], (*box)[3]};
  }
  return box.has_value();
}

hb_bool_t BoundedContourPoint(hb_font_t* font, void* data, hb_codepoint_t glyph, unsigned int point,
                              hb_position_t* x, hb_position_t* y, void*) {
  *x = *y = 0;
  return static_cast<GlyphMetricAdmission*>(data)->admit(glyph) &&
         hb_font_get_glyph_contour_point(hb_font_get_parent(font), glyph, point, x, y);
}

using HbFontOwner = std::unique_ptr<hb_font_t, decltype(&hb_font_destroy)>;

/// Inherits the parent's current face, scale and ppem after each small-cap size change.
HbFontOwner MakeBoundedMetricFont(hb_font_t* parent, GlyphMetricAdmission& admission,
                                  bool vertical) {
  HbFontOwner child(hb_font_create_sub_font(parent), &hb_font_destroy);
  hb_font_funcs_t* functions = hb_font_funcs_create();
  if (hb_font_is_immutable(child.get()) || hb_font_funcs_is_immutable(functions)) {
    admission.work.rejected = true;
    hb_font_funcs_destroy(functions);
    return HbFontOwner(nullptr, &hb_font_destroy);
  }
  if (vertical) {
    hb_font_funcs_set_glyph_v_origin_func(functions, &BoundedVerticalOrigin, nullptr, nullptr);
    hb_font_funcs_set_glyph_v_advance_func(functions, &BoundedVerticalAdvance, nullptr, nullptr);
  }
  if (admission.variableComplexity) {
    hb_font_funcs_set_glyph_h_advance_func(functions, &BoundedHorizontalAdvance, nullptr, nullptr);
    hb_font_funcs_set_glyph_extents_func(functions, &BoundedExtents, nullptr, nullptr);
    hb_font_funcs_set_glyph_contour_point_func(functions, &BoundedContourPoint, nullptr, nullptr);
  }
  hb_font_funcs_make_immutable(functions);
  hb_font_set_funcs(child.get(), functions, &admission, nullptr);
  hb_font_funcs_destroy(functions);
  return child;
}

/// The selected budget aliases the caller's context or fallback through synchronous shaping.
TextBackend::ShapingContext::WorkBudget& SelectMetricWork(
    const TextBackend::ShapingContext* context, TextBackend::ShapingContext::WorkBudget& fallback) {
  return context && context->work ? *context->work : fallback;
}

/// Synthesizes a common origin for upright glyphs when the font has no vertical origin.
std::optional<hb_position_t> SynthesizedVerticalOrigin(hb_font_t* parent,
                                                       const GlyphMetricAdmission& admission) {
  FT_Face face = hb_ft_font_get_ft_face(parent);
  if (!face || !face->size || !FT_IS_SCALABLE(face) || FT_HAS_VERTICAL(face) ||
      admission.manager.sfntTable(admission.handle, "VORG")) {
    return std::nullopt;
  }
  const int ascent = SynthesizedVerticalOriginAscent(admission.manager, admission.handle);
  if (ascent <= 0) {
    return std::nullopt;
  }
  const FT_Pos origin = FT_MulFix(ascent, face->size->metrics.y_scale);
  return origin > 0 && origin <= std::numeric_limits<hb_position_t>::max()
             ? std::optional(static_cast<hb_position_t>(origin))
             : std::nullopt;
}

/// Uses a range-local child for synthesized origins and bounded metric calls.
bool ShapeWithMetricAdmission(hb_font_t* parent, hb_buffer_t* buffer, const hb_feature_t* features,
                              unsigned int numFeatures, GlyphMetricAdmission& admission) {
  if (admission.rejected()) {
    return false;
  }
  admission.selectSize(parent);
  admission.bounded = !admission.manager.isTrustedFont(admission.handle);
  const bool vertical = hb_buffer_get_direction(buffer) == HB_DIRECTION_TTB;
  admission.synthesizedOrigin =
      vertical ? SynthesizedVerticalOrigin(parent, admission) : std::nullopt;
  HbFontOwner metricFont(nullptr, &hb_font_destroy);
  if (admission.variableComplexity ||
      (vertical && (admission.bounded || admission.synthesizedOrigin))) {
    metricFont = MakeBoundedMetricFont(parent, admission, vertical);
  }
  if (admission.rejected()) {
    return false;
  }
  const std::size_t characters = hb_buffer_get_length(buffer);
  if (!admission.admitLayoutVariations(1, characters)) {
    return false;
  }
  hb_shape(metricFont ? metricFont.get() : parent, buffer, features, numFeatures);
  // Substitutions can add glyphs.
  const std::size_t glyphs = std::max<std::size_t>(hb_buffer_get_length(buffer), characters);
  return admission.admitLayoutVariations(0, glyphs - characters) && !admission.rejected();
}

/// Returns the first advance of a bounded pair/solo probe without retaining callback state.
std::optional<double> ShapeFirstAdvance(hb_font_t* font, std::span<const uint32_t> codepoints,
                                        hb_direction_t direction, double pixelScaleX,
                                        double pixelScaleY, GlyphMetricAdmission& admission,
                                        const TextBackend::ShapingContext* context = nullptr,
                                        bool enableKerning = true) {
  hb_buffer_t* buffer = hb_buffer_create();
  hb_buffer_add_codepoints(buffer, codepoints.data(), codepoints.size(), 0, codepoints.size());
  hb_buffer_set_direction(buffer, direction);
  hb_buffer_set_script(buffer, context ? HB_SCRIPT_INVALID : HB_SCRIPT_LATIN);
  hb_buffer_guess_segment_properties(buffer);
  const hb_feature_t withoutKerning{HB_TAG('k', 'e', 'r', 'n'), 0, 0, UINT_MAX};
  if (!ShapeWithMetricAdmission(font, buffer, enableKerning ? nullptr : &withoutKerning,
                                enableKerning ? 0 : 1, admission)) {
    hb_buffer_destroy(buffer);
    return std::nullopt;
  }
  unsigned int count = 0;
  const hb_glyph_position_t* positions = hb_buffer_get_glyph_positions(buffer, &count);
  std::optional<double> advance;
  if (count != 0) {
    advance = direction == HB_DIRECTION_TTB
                  ? std::abs(static_cast<double>(positions[0].y_advance) * pixelScaleY)
                  : static_cast<double>(positions[0].x_advance) * pixelScaleX;
  }
  hb_buffer_destroy(buffer);
  return advance;
}

hb_direction_t PairShapingDirection(const TextBackend::ShapingContext* context, bool vertical,
                                    TextOrientation orientation, uint32_t codepoint) {
  const bool upright = vertical && !UsesSidewaysMetrics(orientation, codepoint);
  const auto fallback = upright ? HB_DIRECTION_TTB : HB_DIRECTION_LTR;
  return ResolvedShapingDirection(context, fallback, upright, 2, context != nullptr);
}

std::array<uint32_t, 2> LogicalPair(uint32_t previous, uint32_t current, hb_direction_t direction) {
  return direction == HB_DIRECTION_RTL ? std::array{current, previous}
                                       : std::array{previous, current};
}

/// The same substitutions in both probes isolate positioning from already-contextual joining.
double ContextPairAdjustment(hb_font_t* font, std::span<const uint32_t> pair,
                             hb_direction_t direction, double scaleX, double scaleY,
                             GlyphMetricAdmission& admission,
                             const TextBackend::ShapingContext& context) {
  if (context.work && !context.work->consume(pair.size() * 2)) {
    return 0;
  }
  const auto enabled =
      ShapeFirstAdvance(font, pair, direction, scaleX, scaleY, admission, &context, true);
  const auto disabled =
      ShapeFirstAdvance(font, pair, direction, scaleX, scaleY, admission, &context, false);
  return enabled && disabled ? *enabled - *disabled : 0;
}

bool ValidKerningFaces(const FontManager& manager, FontHandle previous, FontHandle current,
                       float currentSize) {
  return manager.fontsShareFamily(previous, current) && std::isfinite(currentSize) &&
         currentSize > 0;
}

bool AdmitContextualShaping(const TextBackend::ShapingContext* context, size_t bytes) {
  return !context || !context->work ||
         context->work->consume(bytes, context->detected.valid ? 0 : context->byteLength);
}

/// A context that adds no characters leaves the range shaped as without one.
const TextBackend::ShapingContext* ContextWithInformation(
    const TextBackend::ShapingContext* context, size_t bytes) {
  return context && ContextAddsShapingInformation(*context, bytes) ? context : nullptr;
}

struct ShapingOrder {
  std::optional<bool> backward;
  bool mixed = false;

  void observe(hb_direction_t direction) {
    const bool value = HB_DIRECTION_IS_BACKWARD(direction);
    mixed = mixed || (backward && *backward != value);
    backward = value;
  }

  std::optional<bool> output(bool logical) const {
    return logical ? std::optional<bool>(false) : (mixed ? std::nullopt : backward);
  }
};

struct ShapingFeatures {
  std::array<hb_feature_t, 8> values;
  unsigned int count = 0;
};

ShapingFeatures MakeShapingFeatures(bool smallCaps, bool kerning,
                                    const TextBackend::ShapingContext* context) {
  ShapingFeatures result;
  if (smallCaps) {
    result.values[result.count++] = {HB_TAG('s', 'm', 'c', 'p'), 1, 0, UINT_MAX};
  }
  if (!kerning) {
    result.values[result.count++] = {HB_TAG('k', 'e', 'r', 'n'), 0, 0, UINT_MAX};
  }
  if (context && context->suppressOptionalSubstitutions) {
    constexpr hb_tag_t tags[] = {HB_TAG('l', 'i', 'g', 'a'), HB_TAG('c', 'l', 'i', 'g'),
                                 HB_TAG('c', 'a', 'l', 't'), HB_TAG('d', 'l', 'i', 'g'),
                                 HB_TAG('h', 'l', 'i', 'g')};
    for (hb_tag_t tag : tags) {
      result.values[result.count++] = {tag, 0, 0, UINT_MAX};
    }
  }
  if (context && context->suppressRligForAnalysis) {
    result.values[result.count++] = {HB_TAG('r', 'l', 'i', 'g'), 0, 0, UINT_MAX};
  }
  return result;
}

}  // namespace

bool TextBackendFull::hasSmallCapsFeatureForRun(FontHandle font, std::string_view text,
                                                size_t offset, size_t length, bool vertical,
                                                TextOrientation orientation,
                                                const ShapingContext* context) const {
  if (offset > text.size() || length > text.size() - offset ||
      (context && context->work && !AdmitContextualShaping(context, length))) {
    return false;
  }
  const ShapingContext* detection =
      context && ContextAddsShapingInformation(*context, length) ? context : nullptr;
  const auto properties = DetectShapingScript(text, detection, offset, length, vertical,
                                              orientation, detectedContextBytes_);
  hb_font_t* hbFont = getOrCreateHbFont(font);
  return HasRunSmallCaps(hbFont, properties.script,
                         RunLanguage(hbFont, properties.script, HB_LANGUAGE_INVALID, context));
}

TextBackend::ShapedRun TextBackendFull::shapeRunImpl(
    FontHandle font, float fontSizePx, std::string_view spanText, size_t byteOffset,
    size_t byteLength, bool isVertical, TextOrientation textOrientation, FontVariant fontVariant,
    bool enableKerning, bool forceLogicalOrder, const ShapingContext* context,
    const VariationRequest* variations) const {
  if (!AdmitContextualShaping(context, byteLength)) {
    return {};
  }
  TextBackend::ShapingContext::WorkBudget localMetricWork{0, 0};
  auto& metricWork = SelectMetricWork(context, localMetricWork);
  shapedBytes_ += byteLength;
  const ShapingContext* const featureContext = context;
  context = ContextWithInformation(context, byteLength);
  HbFontEntry* entry = getOrCreateHbFontEntry(font);
  VariationCall call(variations, metricWork);
  if (!entry || !VariationGuard::admit(*entry, call.settings, call.budget)) {
    return {};
  }
  VariationGuard variationGuard(entry, &call.settings);
  hb_font_t* hbFont = entry->font;

  FT_Face ftFace = hb_ft_font_get_ft_face(hbFont);
  if (!PrepareShapingSize(hbFont, ftFace, fontSizePx)) {
    return {};
  }
  variationGuard.syncHarfBuzz();
  GlyphMetricAdmission metricAdmission{fontManager_,
                                       font,
                                       metricWork,
                                       delegatedVerticalOriginCalls_,
                                       delegatedVerticalAdvanceCalls_,
                                       variableGlyphLoads_,
                                       variableLoadComplexity(font, *entry, call.settings),
                                       call.budget,
                                       call.measurements,
                                       AppliedFontVariations(fontManager_, font, call.settings)};

  // With FreeType-backed fonts, HarfBuzz returns positions in 26.6 fixed-point pixels at the
  // face's current size: a multiple of fontSizePx for scalable fonts, the strike's ppem for
  // bitmap fonts. Scale accordingly to get document-pixel coordinates.
  const double pixelScaleX = pixelScaleForFaceSize(hbFont, ftFace, fontSizePx, true);
  const double pixelScaleY = pixelScaleForFaceSize(hbFont, ftFace, fontSizePx, false);

  // Detect direction and script from the text chunk.
  const char* chunkData = spanText.data() + byteOffset;
  const auto scriptProperties =
      DetectShapingScript(spanText, context, byteOffset, byteLength, isVertical, textOrientation,
                          detectedContextBytes_);
  const bool useVerticalShaping = scriptProperties.vertical;
  const auto detectedDirection = scriptProperties.direction;
  const auto detectedScript = scriptProperties.script;
  const auto smallCaps = PrepareSmallCaps(hbFont, scriptProperties, featureContext, chunkData,
                                          byteLength, fontVariant);
  const auto detectedLanguage = smallCaps.language;
  const bool useSmcpFeature = smallCaps.useFeature;
  // Synthesized small caps shape an uppercased copy of the range, which has no context.
  const ShapingContext* const shapingContext = smallCaps.text.empty() ? context : nullptr;

  // Lambda to shape a byte range and collect results.
  // rangeStart/rangeEnd are byte offsets relative to the start of `text`.
  std::vector<ShapedGlyphInfo> allGlyphs;
  ShapingOrder order;

  auto shapeRange = [&](const char* text, size_t rangeStart, size_t rangeEnd, bool isSmallCapRange,
                        hb_feature_t* features, unsigned int numFeatures) {
    variationGuard.syncHarfBuzz();
    hb_buffer_t* buf = hb_buffer_create();
    const int64_t clusterOffset =
        AddShapingRange(buf, text, rangeStart, rangeEnd, spanText, byteOffset, shapingContext);

    const auto direction =
        ResolvedShapingDirection(featureContext, detectedDirection, useVerticalShaping,
                                 hb_buffer_get_length(buf), shapingContext != nullptr);
    order.observe(direction);
    hb_buffer_set_direction(buf, direction);
    hb_buffer_set_script(buf, detectedScript);
    hb_buffer_set_language(buf, detectedLanguage);
    if (!ShapeWithMetricAdmission(hbFont, buf, features, numFeatures, metricAdmission)) {
      hb_buffer_destroy(buf);
      return;
    }

    unsigned int count = 0;
    const hb_glyph_info_t* infos = hb_buffer_get_glyph_infos(buf, &count);
    const hb_glyph_position_t* positions = hb_buffer_get_glyph_positions(buf, &count);
    for (unsigned int i = 0; i < count; ++i) {
      hb_glyph_info_t info = infos[i];
      info.cluster = static_cast<unsigned int>(static_cast<int64_t>(info.cluster) + clusterOffset);
      allGlyphs.push_back({info, positions[i], isSmallCapRange});
    }
    hb_buffer_destroy(buf);
  };

  auto features = MakeShapingFeatures(useSmcpFeature, enableKerning, featureContext);

  if (!ShapeVariantRanges(ftFace, hbFont, fontSizePx, chunkData, byteLength, smallCaps,
                          features.values.data(), features.count, shapeRange)) {
    return {};
  }

  if (metricAdmission.rejected()) {
    return {};
  }

  metricAdmission.selectSize(hbFont);
  const HorizontalAdvance horizontalAdvance = [&](hb_codepoint_t glyph) {
    return metricAdmission.horizontalAdvance(hbFont, glyph);
  };
  auto result =
      ConvertShapedRun(allGlyphs, horizontalAdvance, pixelScaleX, pixelScaleY, spanText, byteOffset,
                       isVertical, useVerticalShaping, textOrientation, forceLogicalOrder);
  if (metricAdmission.rejected()) {
    return {};
  }
  result.backward = order.output(forceLogicalOrder);
  return result;
}

// ---------------------------------------------------------------------------
// Cross-span kerning
// ---------------------------------------------------------------------------

double TextBackendFull::crossSpanKern(FontHandle prevFont, float prevSizePx, FontHandle curFont,
                                      float curSizePx, uint32_t prevCodepoint,
                                      uint32_t curCodepoint, bool isVertical) const {
  return crossSpanKern(prevFont, prevSizePx, curFont, curSizePx, prevCodepoint, curCodepoint,
                       isVertical, TextOrientation::Mixed);
}

double TextBackendFull::crossSpanKern(FontHandle prevFont, float prevSizePx, FontHandle curFont,
                                      float curSizePx, uint32_t prevCodepoint,
                                      uint32_t curCodepoint, bool isVertical,
                                      TextOrientation textOrientation) const {
  return crossSpanKernImpl(prevFont, prevSizePx, curFont, curSizePx, prevCodepoint, curCodepoint,
                           isVertical, textOrientation, nullptr);
}

double TextBackendFull::crossSpanKern(FontHandle previousFont, float previousSize,
                                      FontHandle currentFont, float currentSize,
                                      uint32_t previousCodepoint, uint32_t currentCodepoint,
                                      bool vertical, TextOrientation orientation,
                                      const ShapingContext& context) const {
  return crossSpanKernImpl(previousFont, previousSize, currentFont, currentSize, previousCodepoint,
                           currentCodepoint, vertical, orientation, &context);
}

double TextBackendFull::crossSpanKernWithVariations(FontHandle previousFont, float previousSize,
                                                    FontHandle currentFont, float currentSize,
                                                    uint32_t previousCodepoint,
                                                    uint32_t currentCodepoint, bool vertical,
                                                    TextOrientation orientation,
                                                    const ShapingContext* context,
                                                    const VariationRequest& variations) const {
  return crossSpanKernImpl(previousFont, previousSize, currentFont, currentSize, previousCodepoint,
                           currentCodepoint, vertical, orientation, context, &variations);
}

double TextBackendFull::crossSpanKernImpl(FontHandle prevFont, float prevSizePx, FontHandle curFont,
                                          float curSizePx, uint32_t prevCodepoint,
                                          uint32_t curCodepoint, bool isVertical,
                                          TextOrientation textOrientation,
                                          const ShapingContext* context,
                                          const VariationRequest* variations) const {
  if (!ValidKerningFaces(fontManager_, prevFont, curFont, curSizePx)) {
    return 0.0;
  }
  HbFontEntry* entry = getOrCreateHbFontEntry(prevFont);
  TextBackend::ShapingContext::WorkBudget localWork{0, 0};
  auto& metricWork = SelectMetricWork(context, localWork);
  VariationCall call(variations, metricWork);
  if (!entry || !VariationGuard::admit(*entry, call.settings, call.budget)) {
    return 0.0;
  }
  VariationGuard variationGuard(entry, &call.settings);
  hb_font_t* hbFont = entry->font;

  FT_Face ftFace = hb_ft_font_get_ft_face(hbFont);
  if (!PrepareShapingSize(hbFont, ftFace, prevSizePx)) {
    return 0.0;
  }
  variationGuard.syncHarfBuzz();

  const double pixelScaleX = pixelScaleForFaceSize(hbFont, ftFace, prevSizePx, true);
  const double pixelScaleY = pixelScaleForFaceSize(hbFont, ftFace, prevSizePx, false);

  GlyphMetricAdmission metricAdmission{
      fontManager_,
      prevFont,
      metricWork,
      delegatedVerticalOriginCalls_,
      delegatedVerticalAdvanceCalls_,
      variableGlyphLoads_,
      variableLoadComplexity(prevFont, *entry, call.settings),
      call.budget,
      call.measurements,
      AppliedFontVariations(fontManager_, prevFont, call.settings)};

  const auto direction = PairShapingDirection(context, isVertical, textOrientation, curCodepoint);
  const auto pair = LogicalPair(prevCodepoint, curCodepoint, direction);
  if (context) {
    return ContextPairAdjustment(hbFont, pair, direction, pixelScaleX, pixelScaleY, metricAdmission,
                                 *context);
  }
  const auto paired =
      ShapeFirstAdvance(hbFont, pair, direction, pixelScaleX, pixelScaleY, metricAdmission);
  if (!paired) {
    return 0.0;
  }
  const std::array solo{prevCodepoint};
  const auto standalone =
      ShapeFirstAdvance(hbFont, solo, direction, pixelScaleX, pixelScaleY, metricAdmission);
  return standalone ? *paired - *standalone : 0.0;
}

}  // namespace donner::svg
