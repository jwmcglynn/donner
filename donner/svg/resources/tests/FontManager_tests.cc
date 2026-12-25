#include "donner/svg/resources/FontManager.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <fstream>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "donner/base/PackagedResource.h"
#include "donner/base/ParseWarningSink.h"
#include "donner/base/fonts/SfntUtils.h"
#include "donner/base/tests/BaseTestUtils.h"
#include "donner/css/parser/StylesheetParser.h"
#include "donner/svg/core/FontStretch.h"
#include "donner/svg/core/FontStyle.h"
#include "donner/svg/resources/FontMetadata.h"
#include "donner/svg/text/tests/TextTierTestUtils.h"
#include "embed_resources/PublicSansFont.h"

using testing::Eq;

namespace donner::svg {

struct FontManagerTestAccess {
  static bool ReplaceFontData(FontManager& manager, FontHandle handle,
                              std::span<const uint8_t> data,
                              FontDataTrust trust = FontDataTrust::Untrusted) {
    return manager.loadFontDataIntoEntity(handle.entity(), data, trust);
  }

  static bool HasPersistentBudgetState(const Registry& registry) {
    return registry.ctx().contains<FontManager::FontBudgetContext>();
  }

  static size_t NumValidationRejectedSources(const FontManager& manager) {
    return manager.numValidationRejectedSources();
  }

  static size_t CompressedFontDecompressionAttempts(const FontManager& manager) {
    return manager.compressedFontDecompressionAttempts();
  }

  static size_t NumFailedCompressedFonts(const FontManager& manager) {
    return manager.numFailedCompressedFonts();
  }
};

namespace {

/// Write \p text to the stderr file descriptor unbuffered, for death-test output matching.
void WriteStderr(std::string_view text) {
  (void)write(STDERR_FILENO, text.data(), text.size());
}

bool SameFontDomainOwner(const std::weak_ptr<const void>& first,
                         const std::weak_ptr<const void>& second) {
  return !first.owner_before(second) && !second.owner_before(first);
}

TEST(FontManagerTest, FontDomainIdentityIsReadOnlySharedAndLifetimeSpecific) {
  std::optional<Registry> registry;
  registry.emplace();
  const Registry* address = &*registry;
  std::weak_ptr<const void> previous;
  const std::weak_ptr<const void> empty;
  {
    FontManager first(*registry, 1);
    FontManager loader(*registry);
    EXPECT_THAT(SameFontDomainOwner(first.fontDomainIdentity().owner, empty), Eq(true));
    EXPECT_THAT(SameFontDomainOwner(loader.fontDomainIdentity().owner, empty), Eq(true));
    EXPECT_THAT(FontManagerTestAccess::HasPersistentBudgetState(*registry), Eq(false));
    // The read-only identity query must not let the first manager's one-byte cap become policy.
    ASSERT_THAT(static_cast<bool>(loader.loadFontData(embedded::kPublicSansMediumOtf)), Eq(true));
    previous = loader.fontDomainIdentity().owner;
    EXPECT_THAT(previous.expired(), Eq(false));
    EXPECT_THAT(loader.fontDomainIdentity().retainedStorageBytes, testing::Gt(0u));
    EXPECT_THAT(SameFontDomainOwner(first.fontDomainIdentity().owner, previous), Eq(true));
    EXPECT_THAT(SameFontDomainOwner(previous, empty), Eq(false));
  }
  registry.reset();
  EXPECT_THAT(previous.expired(), Eq(true));
  EXPECT_THAT(SameFontDomainOwner(previous, empty), Eq(false));
  registry.emplace();
  ASSERT_THAT(&*registry, Eq(address));
  FontManager replacement(*registry);
  ASSERT_THAT(static_cast<bool>(replacement.loadFontData(embedded::kPublicSansMediumOtf)),
              Eq(true));
  EXPECT_THAT(SameFontDomainOwner(previous, replacement.fontDomainIdentity().owner), Eq(false));
}

TEST(FontManagerTest, RawLoadRenderingMetadataIsOwnedPerNewHandleAndOldOverloadRemains) {
  Registry registry;
  FontManager manager(registry);
  using OldLoad = FontHandle (FontManager::*)(std::span<const uint8_t>, FontDataTrust);
  const OldLoad oldLoad = &FontManager::loadFontData;
  const auto& bytes = embedded::kPublicSansMediumOtf;
  const FontHandle raw = (manager.*oldLoad)(bytes, FontDataTrust::Trusted);
  ASSERT_THAT(static_cast<bool>(raw), Eq(true));
  EXPECT_THAT(manager.providerFaceRequest(raw), Eq(std::nullopt));
  std::vector<FontHandle> handles;
  for (const FontStyle style : {FontStyle::Normal, FontStyle::Italic, FontStyle::Oblique}) {
    FontDataRenderingOptions options{FontFaceRequest{700, style}, true, true};
    const FontHandle font = manager.loadFontData(bytes, FontDataTrust::Trusted, options);
    ASSERT_THAT(static_cast<bool>(font), Eq(true));
    EXPECT_THAT(font, testing::Ne(raw));
    for (const FontHandle previous : handles) {
      EXPECT_THAT(font, testing::Ne(previous));
    }
    EXPECT_THAT(manager.providerFaceRequest(font), testing::Optional(*options.providerRequest));
    EXPECT_THAT(manager.isGenericSansProviderFont(font), Eq(true));
    EXPECT_THAT(manager.isImmutableCatalogFont(font), Eq(true));
    handles.push_back(font);
    options.providerRequest.reset();
    EXPECT_THAT(manager.providerFaceRequest(font), testing::Optional(FontFaceRequest{700, style}));
  }
  EXPECT_THAT(manager.providerFaceRequest(raw), Eq(std::nullopt));
}

TEST(FontManagerTest, RawLoadRenderingMetadataCannotBypassAdmission) {
  Registry registry;
  FontManager manager(registry, 1);
  const FontDataRenderingOptions options{FontFaceRequest{700, FontStyle::Italic}, true, true};
  EXPECT_THAT(static_cast<bool>(manager.loadFontData(embedded::kPublicSansMediumOtf,
                                                     FontDataTrust::Trusted, options)),
              Eq(false));
  EXPECT_THAT(static_cast<bool>(
                  manager.loadFontData(embedded::kPublicSansMediumOtf, FontDataTrust::Trusted)),
              Eq(false));
}

struct TestCacheComponent {
  int value = 0;
};

/// Read a file from disk into a byte vector.
std::vector<uint8_t> readFile(const std::string& path) {
  std::ifstream file(path, std::ios::binary);
  return std::vector<uint8_t>(std::istreambuf_iterator<char>(file),
                              std::istreambuf_iterator<char>());
}

std::vector<uint8_t> WithCompressedFlavor(std::vector<uint8_t> data, uint32_t flavor) {
  EXPECT_GE(data.size(), 8u);
  if (data.size() < 8) {
    return {};
  }
  data[4] = static_cast<uint8_t>(flavor >> 24);
  data[5] = static_cast<uint8_t>(flavor >> 16);
  data[6] = static_cast<uint8_t>(flavor >> 8);
  data[7] = static_cast<uint8_t>(flavor);
  return data;
}

/// A FontFamilyProvider that serves a fixed set of family names (Public Sans bytes for all) and
/// counts calls, so tests can prove exactly when the provider is consulted.
class FakeFontProvider : public FontFamilyProvider {
public:
  explicit FakeFontProvider(std::vector<std::string> families) : families_(std::move(families)) {}

  std::vector<FontFamilyInfo> families() const override {
    std::vector<FontFamilyInfo> out;
    for (const std::string& name : families_) {
      out.push_back(FontFamilyInfo{name, FontSource::Bundled, FontCategory::SansSerif});
    }
    return out;
  }

  bool hasFamily(std::string_view family) const override {
    ++hasFamilyCalls;
    for (const std::string& name : families_) {
      if (name == family) {
        return true;
      }
    }
    return false;
  }

  std::vector<uint8_t> loadFamilyData(std::string_view family,
                                      const FontFaceRequest& request) const override {
    ++loadCalls;
    lastRequest = request;
    if (!hasFamily(family)) {
      return {};
    }
    return std::vector<uint8_t>(embedded::kPublicSansMediumOtf.begin(),
                                embedded::kPublicSansMediumOtf.end());
  }

  mutable int loadCalls = 0;
  mutable int hasFamilyCalls = 0;
  mutable FontFaceRequest lastRequest;

private:
  std::vector<std::string> families_;
};

/// A provider that genuinely serves different bytes per requested face, which is what the
/// interface allows: a family is a set of faces, and asking for bold is a different question from
/// asking for regular. Every answer is Public Sans with a distinct amount of trailing padding, so
/// the loaded byte count says which face was served.
class VariantFontProvider : public FontFamilyProvider {
public:
  explicit VariantFontProvider(std::string family) : family_(std::move(family)) {}

  /// Trailing padding, and so the loaded size, that @p request is answered with.
  static size_t PaddingFor(const FontFaceRequest& request) {
    return 1u + static_cast<size_t>(request.weight) +
           1000u * static_cast<size_t>(static_cast<int>(request.style)) +
           100000u * static_cast<size_t>(static_cast<int>(request.stretch));
  }

  /// The exact loaded byte count this provider answers @p request with.
  static size_t SizeFor(const FontFaceRequest& request) {
    return embedded::kPublicSansMediumOtf.size() + PaddingFor(request);
  }

  std::vector<FontFamilyInfo> families() const override {
    return {FontFamilyInfo{family_, FontSource::Bundled, FontCategory::SansSerif}};
  }

  bool hasFamily(std::string_view family) const override { return family == family_; }

  std::vector<uint8_t> loadFamilyData(std::string_view family,
                                      const FontFaceRequest& request) const override {
    ++loadCalls;
    if (!hasFamily(family)) {
      return {};
    }
    // Padding after the last table leaves a valid sfnt whose size identifies the face.
    std::vector<uint8_t> data(embedded::kPublicSansMediumOtf.begin(),
                              embedded::kPublicSansMediumOtf.end());
    data.resize(SizeFor(request), 0);
    return data;
  }

  mutable int loadCalls = 0;

private:
  std::string family_;
};

size_t RetainedCharge(std::span<const uint8_t> data) {
  auto sfnt = fonts::SfntFont::Validate(data);
  EXPECT_TRUE(sfnt.has_value());
  const auto metadata = ParseFontMetadata(data);
  const size_t familyBytes = metadata ? metadata->familyName.capacity() + 1 : 0;
  return data.size() + (sfnt ? sfnt->retainedBytes() : 0) + familyBytes;
}

size_t SetFamilyInitial(std::vector<uint8_t>& data, size_t record, size_t strings,
                        uint16_t initial) {
  if (record + 12 > data.size()) {
    return 0;
  }
  const uint16_t nameId = fonts::ReadBe16(data.data() + record + 6);
  if (fonts::ReadBe16(data.data() + record) != 3 || (nameId != 1 && nameId != 16)) {
    return 0;
  }
  const size_t start = strings + fonts::ReadBe16(data.data() + record + 10);
  if (fonts::ReadBe16(data.data() + record + 8) < 2 || start + 2 > data.size()) {
    return 0;
  }
  data[start] = static_cast<uint8_t>(initial >> 8);
  data[start + 1] = static_cast<uint8_t>(initial);
  return 1;
}

std::vector<uint8_t> WithFamilyInitial(std::span<const uint8_t> source, uint16_t initial) {
  std::vector<uint8_t> data(source.begin(), source.end());
  const auto sfnt = fonts::SfntFont::Validate(data);
  EXPECT_THAT(sfnt.has_value(), testing::IsTrue());
  if (!sfnt) {
    return {};
  }
  const auto table = sfnt->findTable(data, "name");
  EXPECT_THAT(table.has_value(), testing::IsTrue());
  if (!table || table->size() < 6) {
    return {};
  }
  const size_t offset = table->data() - data.data();
  const size_t strings = offset + fonts::ReadBe16(table->data() + 4);
  size_t changed = 0;
  for (size_t i = 0; i < fonts::ReadBe16(table->data() + 2); ++i) {
    changed += SetFamilyInitial(data, offset + 6 + i * 12, strings, initial);
  }
  EXPECT_GT(changed, 0u);
  return data;
}

/// Builds a `@font-face` rule for @p familyName backed by the embedded Public Sans bytes.
css::FontFace MakeEmbeddedFace(std::string_view familyName) {
  css::FontFace face;
  face.familyName = RcString(familyName);
  css::FontFaceSource source;
  source.kind = css::FontFaceSource::Kind::Data;
  source.payload = std::make_shared<const std::vector<uint8_t>>(
      embedded::kPublicSansMediumOtf.begin(), embedded::kPublicSansMediumOtf.end());
  source.trusted = true;
  face.sources.push_back(std::move(source));
  return face;
}

}  // namespace

TEST(FontManagerTest, ActualFamilyIdentitySurvivesManagerLifetimeAndTracksReplacement) {
  Registry registry;
  FontHandle first;
  FontHandle second;
  {
    FontManager manager(registry);
    first = manager.loadFontData(embedded::kPublicSansMediumOtf);
    second = manager.loadFontData(WithFamilyInitial(embedded::kPublicSansMediumOtf, 'p'));
    ASSERT_THAT(static_cast<bool>(first), testing::IsTrue());
    ASSERT_THAT(static_cast<bool>(second), testing::IsTrue());
    ASSERT_NE(first, second);
    EXPECT_THAT(manager.fontsShareFamily(first, second), testing::IsTrue());
  }
  FontManager manager(registry);
  EXPECT_THAT(manager.fontsShareFamily(first, second), testing::IsTrue());
  EXPECT_THAT(FontManagerTestAccess::ReplaceFontData(
                  manager, second, WithFamilyInitial(embedded::kPublicSansMediumOtf, 'Z')),
              testing::IsTrue());
  EXPECT_THAT(manager.fontsShareFamily(first, second), testing::IsFalse());
  EXPECT_THAT(manager.fontsShareFamily(first, first), testing::IsTrue());
  EXPECT_THAT(manager.fontsShareFamily(first, FontHandle{}), testing::IsFalse());
}

TEST(FontManagerTest, UnknownOrLossyFamilyNamesDoNotMatchDifferentHandles) {
  Registry registry;
  FontManager manager(registry);
  const auto firstBytes = WithFamilyInitial(embedded::kPublicSansMediumOtf, 0x100);
  const auto secondBytes = WithFamilyInitial(embedded::kPublicSansMediumOtf, 0x101);
  const auto firstMetadata = ParseFontMetadata(firstBytes);
  const auto secondMetadata = ParseFontMetadata(secondBytes);
  ASSERT_THAT(firstMetadata.has_value(), testing::IsTrue());
  ASSERT_THAT(secondMetadata.has_value(), testing::IsTrue());
  ASSERT_EQ(firstMetadata->familyName, secondMetadata->familyName);
  const FontHandle first = manager.loadFontData(firstBytes);
  const FontHandle second = manager.loadFontData(secondBytes);
  ASSERT_THAT(static_cast<bool>(first), testing::IsTrue());
  ASSERT_THAT(static_cast<bool>(second), testing::IsTrue());
  EXPECT_THAT(manager.fontsShareFamily(first, second), testing::IsFalse());
  EXPECT_THAT(manager.fontsShareFamily(first, first), testing::IsTrue());

  std::vector<uint8_t> unnamed(embedded::kPublicSansMediumOtf.begin(),
                               embedded::kPublicSansMediumOtf.end());
  const auto table = fonts::FindSfntTable(unnamed, "name");
  ASSERT_THAT(table.has_value(), testing::IsTrue());
  ASSERT_GE(table->size(), 6u);
  const size_t offset = table->data() - unnamed.data();
  unnamed[offset + 2] = 0;
  unnamed[offset + 3] = 0;
  const FontHandle noName = manager.loadFontData(unnamed);
  const FontHandle anotherNoName = manager.loadFontData(unnamed);
  ASSERT_THAT(static_cast<bool>(noName), testing::IsTrue());
  ASSERT_THAT(static_cast<bool>(anotherNoName), testing::IsTrue());
  EXPECT_THAT(manager.fontsShareFamily(noName, anotherNoName), testing::IsFalse());
  EXPECT_THAT(manager.fontsShareFamily(noName, noName), testing::IsTrue());
}

TEST(FontManagerTest, ActualFamilyStorageCountsTowardTheAggregateBudget) {
  Registry registry;
  const auto sfnt = fonts::SfntFont::Validate(embedded::kPublicSansMediumOtf);
  ASSERT_THAT(sfnt.has_value(), testing::IsTrue());
  FontManager manager(registry, embedded::kPublicSansMediumOtf.size() + sfnt->retainedBytes());
  EXPECT_THAT(static_cast<bool>(manager.loadFontData(embedded::kPublicSansMediumOtf)),
              testing::IsFalse());
  EXPECT_EQ(manager.loadedFontBytes(), 0u);
  EXPECT_EQ(manager.numLoadedFonts(), 0u);
}

TEST(FontManagerTest, FallbackFontLoads) {
  Registry registry;
  FontManager mgr(registry);
  FontHandle handle = mgr.fallbackFont();
  EXPECT_TRUE(static_cast<bool>(handle));
  EXPECT_TRUE(mgr.isTrustedFont(handle));

  auto data = mgr.fontData(handle);
  EXPECT_FALSE(data.empty());
}

TEST(FontManagerTest, FallbackFontIsCached) {
  Registry registry;
  FontManager mgr(registry);
  FontHandle h1 = mgr.fallbackFont();
  FontHandle h2 = mgr.fallbackFont();
  EXPECT_EQ(h1, h2);
}

TEST(FontManagerTest, MissingPackagedFallbackFontIsSilentAndRetried) {
  // A re-executed child has no borrowed resource views, so it can install its own session. Any
  // diagnostic printed between the two markers breaks the expected adjacent text.
  GTEST_FLAG_SET(death_test_style, "threadsafe");
  EXPECT_EXIT(
      {
        const ResourceBytes packagedBytes = embedded::kPublicSansMediumOtf.load();
        int providerQueries = 0;
        auto session = std::make_shared<PackagedResourceSession>(
            [&providerQueries](const PackagedResource&) -> ResourceBytes {
              ++providerQueries;
              return {};
            });
        if (!packagedBytes || !SetPackagedResourceSession(session)) {
          WriteStderr("setup failed: packaged font unreadable or session not replaceable\n");
          std::_Exit(3);
        }

        Registry registry;
        FontManager mgr(registry);
        WriteStderr("[missing]");
        const bool loadedWhileMissing =
            static_cast<bool>(mgr.fallbackFont()) || static_cast<bool>(mgr.fallbackFont());
        WriteStderr("[/missing] loaded while missing: " + std::to_string(loadedWhileMissing) +
                    ", provider queries: " + std::to_string(providerQueries));
        if (!session->install(embedded::kPublicSansMediumOtf, *packagedBytes)) {
          WriteStderr("setup failed: packaged font install rejected\n");
          std::_Exit(4);
        }
        WriteStderr(", loaded after install: " +
                    std::to_string(static_cast<bool>(mgr.fallbackFont())));
        std::_Exit(0);
      },
      testing::ExitedWithCode(0),
      "\\[missing\\]\\[/missing\\] loaded while missing: 0, provider queries: 1, loaded after "
      "install: 1$");
}

TEST(FontManagerTest, CorruptReinstallKeepsInstalledFallbackFontLoadable) {
  // A re-executed child has no borrowed resource views, so it can install its own session.
  GTEST_FLAG_SET(death_test_style, "threadsafe");
  EXPECT_EXIT(
      {
        const ResourceBytes packagedBytes = embedded::kPublicSansMediumOtf.load();
        auto session = std::make_shared<PackagedResourceSession>(
            [](const PackagedResource&) -> ResourceBytes { return {}; });
        if (!packagedBytes || packagedBytes->empty() || !SetPackagedResourceSession(session) ||
            !session->install(embedded::kPublicSansMediumOtf, *packagedBytes)) {
          WriteStderr("setup failed: packaged font unreadable or not installable\n");
          std::_Exit(3);
        }
        std::vector<uint8_t> corrupt(packagedBytes->begin(), packagedBytes->end());
        corrupt.back() ^= 0xFF;
        const bool corruptAccepted = session->install(embedded::kPublicSansMediumOtf, corrupt);

        Registry registry;
        FontManager mgr(registry);
        const FontHandle handle = mgr.fallbackFont();
        WriteStderr("corrupt accepted: " + std::to_string(corruptAccepted) +
                    ", ready: " + std::to_string(embedded::kPublicSansMediumOtf.ready()) +
                    ", failed: " + std::to_string(embedded::kPublicSansMediumOtf.failed()) +
                    ", fallback loaded: " + std::to_string(static_cast<bool>(handle)) +
                    ", has data: " + std::to_string(!mgr.fontData(handle).empty()));
        std::_Exit(0);
      },
      testing::ExitedWithCode(0),
      "corrupt accepted: 0, ready: 1, failed: 0, fallback loaded: 1, has data: 1$");
}

TEST(FontManagerTest, LoadRawOtfData) {
  Registry registry;
  FontManager mgr(registry);

  // Load the embedded Public Sans font data directly (raw OTF).
  std::vector<uint8_t> data(embedded::kPublicSansMediumOtf.begin(),
                            embedded::kPublicSansMediumOtf.end());
  FontHandle handle = mgr.loadFontData(data);
  EXPECT_TRUE(static_cast<bool>(handle));
  EXPECT_FALSE(mgr.isTrustedFont(handle));

  EXPECT_FALSE(mgr.fontData(handle).empty());
}

TEST(FontManagerTest, EnforcesAggregateLoadedFontBudget) {
  Registry registry;
  std::vector<uint8_t> data(embedded::kPublicSansMediumOtf.begin(),
                            embedded::kPublicSansMediumOtf.end());
  FontManager mgr(registry, RetainedCharge(data));

  EXPECT_TRUE(static_cast<bool>(mgr.loadFontData(data)));
  const size_t validationWorkAfterAdmission = mgr.fontValidationWork();
  EXPECT_GT(validationWorkAfterAdmission, 0u);
  EXPECT_FALSE(static_cast<bool>(mgr.loadFontData(data)));
  EXPECT_EQ(mgr.fontValidationWork(), validationWorkAfterAdmission);
}

TEST(FontManagerTest, AccountsExactFontAndCachedIndexBytes) {
  Registry registry;
  const std::vector<uint8_t> data(embedded::kPublicSansMediumOtf.begin(),
                                  embedded::kPublicSansMediumOtf.end());
  const size_t charge = RetainedCharge(data);
  FontManager mgr(registry, charge * 2);

  EXPECT_EQ(mgr.loadedFontBytes(), 0u);
  EXPECT_EQ(mgr.numLoadedFonts(), 0u);
  ASSERT_TRUE(static_cast<bool>(mgr.loadFontData(data)));
  EXPECT_EQ(mgr.loadedFontBytes(), charge);
  EXPECT_EQ(mgr.numLoadedFonts(), 1u);
  ASSERT_TRUE(static_cast<bool>(mgr.loadFontData(data)));
  EXPECT_EQ(mgr.loadedFontBytes(), charge * 2);
  EXPECT_EQ(mgr.numLoadedFonts(), 2u);
}

TEST(FontManagerTest, EnforcesLoadedFontCountWithoutLeakingBudget) {
  Registry registry;
  const std::vector<uint8_t> data(embedded::kPublicSansMediumOtf.begin(),
                                  embedded::kPublicSansMediumOtf.end());
  FontManager mgr(registry, RetainedCharge(data) * 2, 1);

  ASSERT_TRUE(static_cast<bool>(mgr.loadFontData(data)));
  EXPECT_FALSE(static_cast<bool>(mgr.loadFontData(data)));
  EXPECT_EQ(mgr.numLoadedFonts(), 1u);
  EXPECT_EQ(mgr.loadedFontBytes(), RetainedCharge(data));
}

TEST(FontManagerTest, RejectedFontDoesNotConsumeAggregateBudget) {
  Registry registry;
  FontManager mgr(registry);
  const std::vector<uint8_t> invalid = {0x00, 0x01, 0x00, 0x00};

  EXPECT_FALSE(static_cast<bool>(mgr.loadFontData(invalid)));
  EXPECT_EQ(mgr.loadedFontBytes(), 0u);
  EXPECT_EQ(mgr.numLoadedFonts(), 0u);
}

TEST(FontManagerTest, CffValidationWorkIsAggregateAcrossManagersAndAttempts) {
  Registry registry;
  const std::vector<uint8_t> cff(embedded::kPublicSansMediumOtf.begin(),
                                 embedded::kPublicSansMediumOtf.end());
  FontManager first(registry, FontManager::kDefaultMaximumLoadedFontBytes,
                    FontManager::kDefaultMaximumLoadedFonts, 1);

  EXPECT_FALSE(static_cast<bool>(first.loadFontData(cff)));
  EXPECT_EQ(first.fontValidationWork(), 1u);

  FontManager peer(registry, FontManager::kDefaultMaximumLoadedFontBytes,
                   FontManager::kDefaultMaximumLoadedFonts,
                   FontManager::kDefaultMaximumFontValidationWork);
  EXPECT_EQ(peer.fontValidationWork(), 1u);
  EXPECT_FALSE(static_cast<bool>(peer.loadFontData(cff)));
  EXPECT_EQ(peer.fontValidationWork(), 1u);
}

TEST(FontManagerTest, ExhaustedCffWorkBudgetPreservesReplacementAndAllowsTrueType) {
  Registry registry;
  const std::vector<uint8_t> trueType = readFile("third_party/roboto/Roboto-Regular.ttf");
  const std::vector<uint8_t> cff(embedded::kPublicSansMediumOtf.begin(),
                                 embedded::kPublicSansMediumOtf.end());
  ASSERT_FALSE(trueType.empty());
  FontManager manager(registry, FontManager::kDefaultMaximumLoadedFontBytes,
                      FontManager::kDefaultMaximumLoadedFonts, 0);

  const FontHandle handle = manager.loadFontData(trueType);
  ASSERT_TRUE(static_cast<bool>(handle));
  const std::vector<uint8_t> original(manager.fontData(handle).begin(),
                                      manager.fontData(handle).end());
  EXPECT_FALSE(FontManagerTestAccess::ReplaceFontData(manager, handle, cff));
  ASSERT_EQ(manager.fontData(handle).size(), original.size());
  EXPECT_THAT(manager.fontData(handle), BytesEqual(original));
  EXPECT_EQ(manager.fontValidationWork(), 0u);

  EXPECT_TRUE(FontManagerTestAccess::ReplaceFontData(manager, handle, trueType));
  EXPECT_TRUE(static_cast<bool>(manager.glyphOutlineComplexity(handle, 1)));
}

TEST(FontManagerTest, SuccessfulCffLoadChargesMeasuredValidationWork) {
  Registry registry;
  FontManager manager(registry);
  const std::vector<uint8_t> cff(embedded::kPublicSansMediumOtf.begin(),
                                 embedded::kPublicSansMediumOtf.end());

  ASSERT_TRUE(static_cast<bool>(manager.loadFontData(cff)));
  EXPECT_GT(manager.fontValidationWork(), 0u);
}

TEST(FontManagerTest, PermanentlyRejectedFontFaceSourceIsNotRevalidated) {
  Registry registry;
  FontManager manager(registry, FontManager::kDefaultMaximumLoadedFontBytes,
                      FontManager::kDefaultMaximumLoadedFonts, 1);
  css::FontFace face;
  face.familyName = RcString("RejectedCff");
  css::FontFaceSource source;
  source.kind = css::FontFaceSource::Kind::Data;
  source.payload = std::make_shared<const std::vector<uint8_t>>(
      embedded::kPublicSansMediumOtf.begin(), embedded::kPublicSansMediumOtf.end());
  face.sources.push_back(std::move(source));
  manager.addFontFace(face);

  const FontHandle first = manager.findFont("RejectedCff");
  ASSERT_TRUE(static_cast<bool>(first));
  EXPECT_EQ(manager.fontValidationWork(), 1u);
  EXPECT_EQ(FontManagerTestAccess::NumValidationRejectedSources(manager), 1u);

  EXPECT_EQ(manager.findFont("RejectedCff"), first);
  EXPECT_EQ(manager.fontValidationWork(), 1u);
  EXPECT_EQ(FontManagerTestAccess::NumValidationRejectedSources(manager), 1u);
}

TEST(FontManagerTest, ExhaustedCffWorkDoesNotGrowRejectionMetadataForDistinctSources) {
  Registry registry;
  FontManager manager(registry, FontManager::kDefaultMaximumLoadedFontBytes, 256, 1);
  FontHandle fallback;

  for (int sourceIndex = 0; sourceIndex < 128; ++sourceIndex) {
    css::FontFace face;
    face.familyName = RcString("RejectedCff" + std::to_string(sourceIndex));
    css::FontFaceSource source;
    source.kind = css::FontFaceSource::Kind::Data;
    source.payload = std::make_shared<const std::vector<uint8_t>>(
        embedded::kPublicSansMediumOtf.begin(), embedded::kPublicSansMediumOtf.end());
    face.sources.push_back(std::move(source));
    manager.addFontFace(face);

    const FontHandle resolved = manager.findFont(face.familyName);
    ASSERT_TRUE(static_cast<bool>(resolved));
    if (sourceIndex == 0) {
      fallback = resolved;
    } else {
      EXPECT_EQ(resolved, fallback);
    }
  }

  EXPECT_EQ(manager.fontValidationWork(), 1u);
  EXPECT_EQ(FontManagerTestAccess::NumValidationRejectedSources(manager), 1u);
}

TEST(FontManagerTest, FailedInlineCompressedFontIsNegativeCachedAcrossRepeatedLookups) {
  Registry registry;
  FontManager manager(registry);

  // Truncated WOFF1 payload: valid 'wOFF' magic, fails WoffParser::Parse.
  auto badWoff1 = std::make_shared<const std::vector<uint8_t>>(
      std::vector<uint8_t>{0x77, 0x4F, 0x46, 0x46, 0x00, 0x01, 0x00, 0x00});
  css::FontFace face1;
  face1.familyName = RcString("MalformedWoff1");
  css::FontFaceSource source1;
  source1.kind = css::FontFaceSource::Kind::Data;
  source1.payload = badWoff1;
  face1.sources.push_back(std::move(source1));
  manager.addFontFace(face1);

  const FontHandle fallback = manager.findFont("MalformedWoff1");
  ASSERT_TRUE(static_cast<bool>(fallback));
  EXPECT_EQ(FontManagerTestAccess::CompressedFontDecompressionAttempts(manager), 1u);

  // Repeated layout queries for the same @font-face must not re-parse/re-decompress.
  for (int i = 0; i < 5; ++i) {
    EXPECT_EQ(manager.findFont("MalformedWoff1"), fallback);
  }
  EXPECT_EQ(FontManagerTestAccess::CompressedFontDecompressionAttempts(manager), 1u);

  // A separate @font-face carrying identical malformed bytes in a distinct buffer also hits the
  // content-digest negative cache without repeating decompression.
  css::FontFace duplicateFace;
  duplicateFace.familyName = RcString("MalformedWoff1Duplicate");
  css::FontFaceSource duplicateSource;
  duplicateSource.kind = css::FontFaceSource::Kind::Data;
  duplicateSource.payload = std::make_shared<const std::vector<uint8_t>>(*badWoff1);
  duplicateFace.sources.push_back(std::move(duplicateSource));
  manager.addFontFace(duplicateFace);

  EXPECT_EQ(manager.findFont("MalformedWoff1Duplicate"), fallback);
  EXPECT_EQ(FontManagerTestAccess::CompressedFontDecompressionAttempts(manager), 1u);

  if (IsWoff2BuiltIn()) {
    // Truncated WOFF2 payload: valid 'wOF2' magic, fails Woff2Parser::Decompress.
    auto badWoff2 = std::make_shared<const std::vector<uint8_t>>(
        std::vector<uint8_t>{0x77, 0x4F, 0x46, 0x32, 0x00, 0x01, 0x00, 0x00});
    css::FontFace face2;
    face2.familyName = RcString("MalformedWoff2");
    css::FontFaceSource source2;
    source2.kind = css::FontFaceSource::Kind::Data;
    source2.payload = badWoff2;
    face2.sources.push_back(std::move(source2));
    manager.addFontFace(face2);

    EXPECT_EQ(manager.findFont("MalformedWoff2"), fallback);
    EXPECT_EQ(FontManagerTestAccess::CompressedFontDecompressionAttempts(manager), 2u);
    for (int i = 0; i < 5; ++i) {
      EXPECT_EQ(manager.findFont("MalformedWoff2"), fallback);
    }
    EXPECT_EQ(FontManagerTestAccess::CompressedFontDecompressionAttempts(manager), 2u);
  }
}

TEST(FontManagerTest, FailedCompressedFontNegativeCacheIsBounded) {
  Registry registry;
  FontManager manager(registry);

  const size_t totalDistinct = FontManager::kMaximumFailedCompressedFonts + 32;
  std::vector<std::shared_ptr<const std::vector<uint8_t>>> payloads;
  payloads.reserve(totalDistinct);
  for (size_t i = 0; i < totalDistinct; ++i) {
    auto bytes = std::make_shared<std::vector<uint8_t>>(
        std::vector<uint8_t>{0x77, 0x4F, 0x46, 0x46, static_cast<uint8_t>((i >> 8) & 0xFF),
                             static_cast<uint8_t>(i & 0xFF), 0x00, 0x00});
    payloads.push_back(bytes);
    EXPECT_FALSE(static_cast<bool>(manager.loadFontData(*bytes)));
  }

  EXPECT_EQ(FontManagerTestAccess::CompressedFontDecompressionAttempts(manager), totalDistinct);
  EXPECT_EQ(FontManagerTestAccess::NumFailedCompressedFonts(manager),
            FontManager::kMaximumFailedCompressedFonts);

  // The most recent entry is still in the negative cache and does not repeat decompression.
  EXPECT_FALSE(static_cast<bool>(manager.loadFontData(*payloads.back())));
  EXPECT_EQ(FontManagerTestAccess::CompressedFontDecompressionAttempts(manager), totalDistinct);
}

TEST(FontManagerTest, RetainedBudgetFailureDoesNotNegativeCacheValidCompressedFont) {
  Registry registry;
  const std::vector<uint8_t> validWoff = readFile("donner/base/fonts/testdata/valid-001.woff");
  ASSERT_FALSE(validWoff.empty());

  // Allow at most 1 loaded font so the first load fills the retained-font count budget.
  FontManager manager(registry, FontManager::kDefaultMaximumLoadedFontBytes, 1);
  const std::vector<uint8_t> filler(embedded::kPublicSansMediumOtf.begin(),
                                    embedded::kPublicSansMediumOtf.end());
  const FontHandle fillerHandle = manager.loadFontData(filler, FontDataTrust::Trusted);
  ASSERT_TRUE(static_cast<bool>(fillerHandle));

  // Loading validWoff fails only because the retained budget is full.
  EXPECT_FALSE(static_cast<bool>(manager.loadFontData(validWoff)));
  EXPECT_EQ(FontManagerTestAccess::NumFailedCompressedFonts(manager), 0u);

  // Once the retained budget is freed, validWoff must load cleanly.
  registry.destroy(fillerHandle.entity());
  const FontHandle loaded = manager.loadFontData(validWoff);
  EXPECT_TRUE(static_cast<bool>(loaded));
}

TEST(FontManagerTest, ReplacementUpdatesExactAggregateCharge) {
  Registry registry;
  const std::vector<uint8_t> original(embedded::kPublicSansMediumOtf.begin(),
                                      embedded::kPublicSansMediumOtf.end());
  std::vector<uint8_t> replacement = original;
  replacement.resize(replacement.size() + 17, 0);
  FontManager mgr(registry, RetainedCharge(replacement));

  const FontHandle handle = mgr.loadFontData(original);
  ASSERT_TRUE(static_cast<bool>(handle));
  ASSERT_TRUE(FontManagerTestAccess::ReplaceFontData(mgr, handle, replacement));
  EXPECT_EQ(mgr.fontData(handle).size(), replacement.size());
  EXPECT_EQ(mgr.loadedFontBytes(), RetainedCharge(replacement));
  EXPECT_EQ(mgr.numLoadedFonts(), 1u);
}

TEST(FontManagerTest, RejectedReplacementPreservesOriginalReservation) {
  Registry registry;
  const std::vector<uint8_t> original(embedded::kPublicSansMediumOtf.begin(),
                                      embedded::kPublicSansMediumOtf.end());
  std::vector<uint8_t> oversized = original;
  oversized.resize(oversized.size() + 1, 0);
  const size_t originalCharge = RetainedCharge(original);
  FontManager mgr(registry, originalCharge);

  const FontHandle handle = mgr.loadFontData(original);
  ASSERT_TRUE(static_cast<bool>(handle));
  EXPECT_FALSE(FontManagerTestAccess::ReplaceFontData(mgr, handle, oversized));
  EXPECT_EQ(mgr.fontData(handle).size(), original.size());
  EXPECT_EQ(mgr.loadedFontBytes(), originalCharge);
  EXPECT_EQ(mgr.numLoadedFonts(), 1u);
}

TEST(FontManagerTest, EntityDestructionAndManagerLifecycleReleaseReservations) {
  Registry registry;
  const std::vector<uint8_t> data(embedded::kPublicSansMediumOtf.begin(),
                                  embedded::kPublicSansMediumOtf.end());
  const size_t charge = RetainedCharge(data);
  FontHandle handle;
  {
    FontManager first(registry, charge);
    handle = first.loadFontData(data);
    ASSERT_TRUE(static_cast<bool>(handle));
    EXPECT_EQ(first.loadedFontBytes(), charge);
  }

  FontManager second(registry, charge * 2);
  EXPECT_EQ(second.loadedFontBytes(), charge);
  EXPECT_EQ(second.numLoadedFonts(), 1u);
  registry.destroy(handle.entity());
  EXPECT_EQ(second.loadedFontBytes(), 0u);
  EXPECT_EQ(second.numLoadedFonts(), 0u);
  EXPECT_TRUE(static_cast<bool>(second.loadFontData(data)));
}

TEST(FontManagerTest, ContextOwnedManagerSharesBudgetAcrossManagerLifetimes) {
  Registry registry;
  const std::vector<uint8_t> data(embedded::kPublicSansMediumOtf.begin(),
                                  embedded::kPublicSansMediumOtf.end());
  const size_t charge = RetainedCharge(data);

  FontManager& contextManager = registry.ctx().emplace<FontManager>(registry, charge, 1);
  FontManager peerManager(registry, charge * 2, 2);
  const FontHandle handle = contextManager.loadFontData(data);
  ASSERT_TRUE(static_cast<bool>(handle));
  EXPECT_EQ(contextManager.loadedFontBytes(), charge);
  EXPECT_EQ(contextManager.numLoadedFonts(), 1u);
  EXPECT_EQ(peerManager.loadedFontBytes(), charge);
  EXPECT_EQ(peerManager.numLoadedFonts(), 1u);
  EXPECT_FALSE(static_cast<bool>(peerManager.loadFontData(data)));

  registry.ctx().erase<FontManager>();
  EXPECT_EQ(peerManager.loadedFontBytes(), charge);
  EXPECT_EQ(peerManager.numLoadedFonts(), 1u);

  registry.destroy(handle.entity());
  EXPECT_EQ(peerManager.loadedFontBytes(), 0u);
  EXPECT_EQ(peerManager.numLoadedFonts(), 0u);
  EXPECT_TRUE(static_cast<bool>(peerManager.loadFontData(data)));
}

TEST(FontManagerTest, ConstBudgetQueriesDoNotInstallContextOrSelectCaps) {
  Registry registry;
  const std::vector<uint8_t> data(embedded::kPublicSansMediumOtf.begin(),
                                  embedded::kPublicSansMediumOtf.end());
  const size_t charge = RetainedCharge(data);
  FontManager smallerBudget(registry, charge, 1);
  FontManager largerBudget(registry, charge * 2, 2);
  const FontManager& constSmallerBudget = smallerBudget;
  const FontManager& constLargerBudget = largerBudget;

  EXPECT_FALSE(FontManagerTestAccess::HasPersistentBudgetState(registry));
  EXPECT_EQ(constSmallerBudget.loadedFontBytes(), 0u);
  EXPECT_EQ(constSmallerBudget.numLoadedFonts(), 0u);
  EXPECT_EQ(constLargerBudget.loadedFontBytes(), 0u);
  EXPECT_EQ(constLargerBudget.numLoadedFonts(), 0u);
  EXPECT_FALSE(FontManagerTestAccess::HasPersistentBudgetState(registry));

  ASSERT_TRUE(static_cast<bool>(largerBudget.loadFontData(data)));
  ASSERT_TRUE(static_cast<bool>(largerBudget.loadFontData(data)));
  EXPECT_FALSE(static_cast<bool>(smallerBudget.loadFontData(data)));
  EXPECT_EQ(smallerBudget.loadedFontBytes(), charge * 2);
  EXPECT_EQ(smallerBudget.numLoadedFonts(), 2u);
}

TEST(FontManagerTest, ConcurrentBudgetQueriesAreReadOnly) {
  Registry registry;
  const std::vector<uint8_t> data(embedded::kPublicSansMediumOtf.begin(),
                                  embedded::kPublicSansMediumOtf.end());
  const size_t charge = RetainedCharge(data);
  FontManager manager(registry, charge, 1);
  FontManager peerManager(registry, charge * 2, 2);
  ASSERT_TRUE(static_cast<bool>(manager.loadFontData(data)));
  const FontManager& constManager = manager;
  const FontManager& constPeerManager = peerManager;

  constexpr int kThreadCount = 4;
  constexpr int kReadsPerThread = 1000;
  std::atomic<bool> start{false};
  std::atomic<bool> sawMismatch{false};
  std::vector<std::thread> threads;
  threads.reserve(kThreadCount);
  for (int i = 0; i < kThreadCount; ++i) {
    threads.emplace_back([&] {
      while (!start.load(std::memory_order_acquire)) {}
      for (int read = 0; read < kReadsPerThread; ++read) {
        if (constManager.loadedFontBytes() != charge || constManager.numLoadedFonts() != 1u ||
            constPeerManager.loadedFontBytes() != charge ||
            constPeerManager.numLoadedFonts() != 1u) {
          sawMismatch.store(true, std::memory_order_relaxed);
        }
      }
    });
  }

  start.store(true, std::memory_order_release);
  for (std::thread& thread : threads) {
    thread.join();
  }
  EXPECT_FALSE(sawMismatch.load(std::memory_order_relaxed));
}

TEST(FontManagerTest, LoadWoff1Data) {
  Registry registry;
  FontManager mgr(registry);

  std::vector<uint8_t> woffData = readFile("donner/base/fonts/testdata/valid-001.woff");
  ASSERT_FALSE(woffData.empty()) << "Could not read WOFF test file";

  FontHandle handle = mgr.loadFontData(woffData);
  EXPECT_TRUE(static_cast<bool>(handle));
  EXPECT_FALSE(mgr.isTrustedFont(handle));
  EXPECT_FALSE(mgr.fontData(handle).empty());
  const auto complexity = mgr.glyphOutlineComplexity(handle, 1);
  ASSERT_TRUE(complexity.has_value());

  FontHandle trustedHandle = mgr.loadFontData(woffData, FontDataTrust::Trusted);
  EXPECT_TRUE(static_cast<bool>(trustedHandle));
  EXPECT_TRUE(mgr.isTrustedFont(trustedHandle));
}

TEST(FontManagerTest, CffWorkExhaustionRejectsMislabeledCompressedFontsBeforeDecompression) {
  Registry registry;
  FontManager manager(registry, FontManager::kDefaultMaximumLoadedFontBytes,
                      FontManager::kDefaultMaximumLoadedFonts, 1);
  const std::vector<uint8_t> cff(embedded::kPublicSansMediumOtf.begin(),
                                 embedded::kPublicSansMediumOtf.end());
  EXPECT_FALSE(static_cast<bool>(manager.loadFontData(cff)));
  ASSERT_EQ(manager.fontValidationWork(), 1u);

  const std::vector<uint8_t> mislabeledWoff =
      WithCompressedFlavor(readFile("donner/base/fonts/testdata/valid-001.woff"), 0x00010000);
  ASSERT_FALSE(mislabeledWoff.empty());
  EXPECT_FALSE(static_cast<bool>(manager.loadFontData(mislabeledWoff)));
  EXPECT_FALSE(static_cast<bool>(manager.loadFontData(std::vector<uint8_t>(mislabeledWoff))));

  if (IsWoff2BuiltIn()) {
    const std::vector<uint8_t> mislabeledWoff2 =
        WithCompressedFlavor(readFile("donner/base/fonts/testdata/valid-001.woff2"), 0x00010000);
    ASSERT_FALSE(mislabeledWoff2.empty());
    EXPECT_FALSE(static_cast<bool>(manager.loadFontData(mislabeledWoff2)));
  }

  EXPECT_EQ(FontManagerTestAccess::CompressedFontDecompressionAttempts(manager), 0u);

  const std::vector<uint8_t> trueType = readFile("third_party/roboto/Roboto-Regular.ttf");
  ASSERT_FALSE(trueType.empty());
  EXPECT_TRUE(static_cast<bool>(manager.loadFontData(trueType)));
  EXPECT_EQ(FontManagerTestAccess::CompressedFontDecompressionAttempts(manager), 0u);
}

TEST(FontManagerTest, MislabeledCompressedCffStillLoadsBeforeValidationBudgetExhaustion) {
  Registry registry;
  FontManager manager(registry);
  const std::vector<uint8_t> mislabeledWoff =
      WithCompressedFlavor(readFile("donner/base/fonts/testdata/valid-001.woff"), 0x00010000);
  ASSERT_FALSE(mislabeledWoff.empty());

  const FontHandle handle = manager.loadFontData(mislabeledWoff);
  ASSERT_TRUE(static_cast<bool>(handle));
  EXPECT_GT(manager.fontValidationWork(), 0u);
  EXPECT_EQ(FontManagerTestAccess::CompressedFontDecompressionAttempts(manager), 1u);
  EXPECT_TRUE(FontManagerTestAccess::ReplaceFontData(manager, handle, mislabeledWoff));
  EXPECT_EQ(FontManagerTestAccess::CompressedFontDecompressionAttempts(manager), 2u);
}

TEST(FontManagerTest, ReplacementUsesNewTrustAndRejectedReplacementPreservesOldTrust) {
  Registry registry;
  const std::vector<uint8_t> data(embedded::kPublicSansMediumOtf.begin(),
                                  embedded::kPublicSansMediumOtf.end());
  FontManager mgr(registry);

  const FontHandle handle = mgr.loadFontData(data, FontDataTrust::Trusted);
  ASSERT_TRUE(static_cast<bool>(handle));
  ASSERT_TRUE(mgr.isTrustedFont(handle));

  ASSERT_TRUE(FontManagerTestAccess::ReplaceFontData(mgr, handle, data, FontDataTrust::Untrusted));
  EXPECT_FALSE(mgr.isTrustedFont(handle));

  ASSERT_TRUE(FontManagerTestAccess::ReplaceFontData(mgr, handle, data, FontDataTrust::Trusted));
  EXPECT_TRUE(mgr.isTrustedFont(handle));

  const std::vector<uint8_t> invalid = {0x00, 0x01, 0x00, 0x00};
  EXPECT_FALSE(
      FontManagerTestAccess::ReplaceFontData(mgr, handle, invalid, FontDataTrust::Untrusted));
  EXPECT_TRUE(mgr.isTrustedFont(handle));
}

TEST(FontManagerTest, DocumentFontWithTableInTheDirectoryDoesNotLoad) {
  std::vector<uint8_t> data(embedded::kPublicSansMediumOtf.begin(),
                            embedded::kPublicSansMediumOtf.end());
  constexpr std::string_view kTag = "GPOS";
  size_t record = 12;
  while (record + 16 < data.size() && !std::equal(kTag.begin(), kTag.end(), &data[record])) {
    record += 16;
  }
  ASSERT_LT(record, 12 + size_t{data[5]} * 16) << "The font has no " << kTag;
  std::fill_n(&data[record + 8], 4, uint8_t{0});  // The table starts at the font header.

  Registry registry;
  FontManager manager(registry);
  EXPECT_FALSE(static_cast<bool>(manager.loadFontData(data, FontDataTrust::Untrusted)));
  EXPECT_TRUE(static_cast<bool>(manager.loadFontData(data, FontDataTrust::Trusted)));

  std::fill_n(&data[record + 12], 4, uint8_t{0});
  EXPECT_TRUE(static_cast<bool>(manager.loadFontData(data, FontDataTrust::Untrusted)))
      << "An empty table has no data";
}

TEST(FontManagerTest, InvalidDataReturnsInvalidHandle) {
  Registry registry;
  FontManager mgr(registry);

  // Empty data.
  FontHandle h1 = mgr.loadFontData({});
  EXPECT_FALSE(static_cast<bool>(h1));

  // Garbage data.
  std::vector<uint8_t> garbage = {0x00, 0x01, 0x02, 0x03, 0x04, 0x05};
  FontHandle h2 = mgr.loadFontData(garbage);
  EXPECT_FALSE(static_cast<bool>(h2));
}

TEST(FontManagerTest, InvalidHandleReturnsEmptyMeasurements) {
  Registry registry;
  FontManager mgr(registry);
  FontHandle invalid;
  EXPECT_TRUE(mgr.fontData(invalid).empty());
  EXPECT_FALSE(mgr.isTrustedFont(invalid));
}

TEST(FontManagerTest, FontDataReturnsNonEmpty) {
  Registry registry;
  FontManager mgr(registry);
  FontHandle handle = mgr.fallbackFont();
  ASSERT_TRUE(static_cast<bool>(handle));

  auto data = mgr.fontData(handle);
  EXPECT_FALSE(data.empty());
}

TEST(FontManagerTest, RejectsTruncatedRawSfnt) {
  Registry registry;
  FontManager mgr(registry);
  const std::vector<uint8_t> truncatedSfnt = {0x00, 0x01, 0x00, 0x00};

  EXPECT_FALSE(static_cast<bool>(mgr.loadFontData(truncatedSfnt)));
}

TEST(FontManagerTest, FindFontFallsBackToPublicSans) {
  Registry registry;
  FontManager mgr(registry);

  // No @font-face registered, so any family name should fall back.
  FontHandle handle = mgr.findFont("NonExistentFont");
  EXPECT_TRUE(static_cast<bool>(handle));

  // Should be the same as the fallback.
  FontHandle fallback = mgr.fallbackFont();
  EXPECT_EQ(handle, fallback);
}

TEST(FontManagerTest, FindFontCachesResult) {
  Registry registry;
  FontManager mgr(registry);

  FontHandle h1 = mgr.findFont("Anything");
  FontHandle h2 = mgr.findFont("Anything");
  EXPECT_EQ(h1, h2);
}

TEST(FontManagerTest, AddFontFaceInvalidatesLookupCache) {
  Registry registry;
  FontManager mgr(registry);

  const FontHandle fallbackBefore = mgr.findFont("TestFont");
  ASSERT_TRUE(static_cast<bool>(fallbackBefore));
  EXPECT_EQ(fallbackBefore, mgr.fallbackFont());

  css::FontFace face;
  face.familyName = RcString("TestFont");

  css::FontFaceSource source;
  source.kind = css::FontFaceSource::Kind::Data;
  source.payload = std::make_shared<const std::vector<uint8_t>>(
      embedded::kPublicSansMediumOtf.begin(), embedded::kPublicSansMediumOtf.end());
  face.sources.push_back(std::move(source));

  mgr.addFontFace(face);

  const FontHandle resolvedAfter = mgr.findFont("TestFont");
  EXPECT_TRUE(static_cast<bool>(resolvedAfter));
  EXPECT_NE(resolvedAfter, fallbackBefore);
}

TEST(FontManagerTest, AddFontFaceWithDataSource) {
  Registry registry;
  FontManager mgr(registry);

  // Create a @font-face with inline data from the embedded Public Sans font.
  css::FontFace face;
  face.familyName = RcString("TestFont");

  css::FontFaceSource source;
  source.kind = css::FontFaceSource::Kind::Data;
  source.payload = std::make_shared<const std::vector<uint8_t>>(
      embedded::kPublicSansMediumOtf.begin(), embedded::kPublicSansMediumOtf.end());
  face.sources.push_back(std::move(source));

  mgr.addFontFace(face);

  FontHandle handle = mgr.findFont("TestFont");
  FontHandle secondHandle = mgr.findFont("TestFont");
  EXPECT_TRUE(static_cast<bool>(handle));
  EXPECT_EQ(secondHandle, handle);
  EXPECT_FALSE(mgr.isTrustedFont(handle));

  // The loaded font should be different from the fallback (separate allocation).
  FontHandle fallback = mgr.fallbackFont();
  EXPECT_NE(handle, fallback);

  EXPECT_FALSE(mgr.fontData(handle).empty());
}

/// A style recompute re-announces the document's whole `@font-face` set. Minting a fresh entity
/// for each unchanged declaration would give every text run a new font identity on every unrelated
/// document mutation, invalidating every cache keyed on the font (glyph outlines, backend faces)
/// and stranding a second copy of the bytes on the abandoned entity.
TEST(FontManagerTest, ReAnnouncingUnchangedFontFacesKeepsOneFontIdentity) {
  Registry registry;
  FontManager mgr(registry);

  css::FontFace face;
  face.familyName = RcString("TestFont");
  css::FontFaceSource source;
  source.kind = css::FontFaceSource::Kind::Data;
  source.payload = std::make_shared<const std::vector<uint8_t>>(
      embedded::kPublicSansMediumOtf.begin(), embedded::kPublicSansMediumOtf.end());
  face.sources.push_back(std::move(source));

  mgr.addFontFace(face);
  const FontHandle first = mgr.findFont("TestFont");
  ASSERT_TRUE(static_cast<bool>(first));
  const size_t bytesAfterFirstLoad = mgr.loadedFontBytes();
  EXPECT_EQ(mgr.numLoadedFonts(), 1u);

  for (int recompute = 0; recompute < 20; ++recompute) {
    mgr.addFontFace(face);
    EXPECT_EQ(mgr.findFont("TestFont"), first)
        << "Font identity changed at recompute " << recompute;
    EXPECT_EQ(mgr.numLoadedFonts(), 1u) << "Duplicate font load at recompute " << recompute;
    EXPECT_EQ(mgr.loadedFontBytes(), bytesAfterFirstLoad)
        << "Duplicate font bytes charged at recompute " << recompute;
  }
}

/// Identity reuse is keyed on the declaration, so a rule that names the same family but points at
/// different bytes is a different declaration: it takes a new entity, and the bytes behind the
/// original handle are left exactly as they were. Callers cache parsed faces and rendered outlines
/// against a handle, so swapping bytes underneath a live handle would serve one font's cached
/// geometry for another's.
TEST(FontManagerTest, ReplacingFontFaceDataTakesANewIdentityAndLeavesTheOldBytesIntact) {
  Registry registry;
  FontManager mgr(registry);

  css::FontFace face;
  face.familyName = RcString("TestFont");
  css::FontFaceSource source;
  source.kind = css::FontFaceSource::Kind::Data;
  source.payload = std::make_shared<const std::vector<uint8_t>>(
      embedded::kPublicSansMediumOtf.begin(), embedded::kPublicSansMediumOtf.end());
  face.sources.push_back(std::move(source));
  mgr.addFontFace(face);

  const FontHandle original = mgr.findFont("TestFont");
  ASSERT_TRUE(static_cast<bool>(original));
  const size_t originalSize = mgr.fontData(original).size();
  ASSERT_GT(originalSize, 0u);

  // Same descriptors, different payload: the WOFF form of the same font decompresses to different
  // sfnt bytes than the OTF, so a stale reuse would be visible as an unchanged byte count.
  const std::vector<uint8_t> woff = readFile("donner/base/fonts/testdata/valid-001.woff");
  ASSERT_FALSE(woff.empty()) << "Could not read WOFF test file";
  css::FontFace replacement;
  replacement.familyName = RcString("TestFont");
  css::FontFaceSource replacementSource;
  replacementSource.kind = css::FontFaceSource::Kind::Data;
  replacementSource.payload =
      std::make_shared<const std::vector<uint8_t>>(woff.begin(), woff.end());
  replacement.sources.push_back(std::move(replacementSource));
  mgr.addFontFace(replacement);

  const FontHandle updated = mgr.findFont("TestFont");
  ASSERT_TRUE(static_cast<bool>(updated));
  EXPECT_NE(updated, original) << "New font data must resolve to a new identity.";
  EXPECT_EQ(mgr.fontData(original).size(), originalSize)
      << "The original handle's bytes were swapped underneath it.";
  EXPECT_NE(mgr.fontData(updated).size(), originalSize);
}

TEST(FontManagerTest, ParsedDescriptorsSelectFacesInsteadOfDeclarationOrder) {
  ParseWarningSink disabled = ParseWarningSink::Disabled();
  const css::Stylesheet sheet = css::parser::StylesheetParser::Parse(R"(
    @font-face { font-family: TestFont; src: url(font.otf); font-weight: bold; }
    @font-face { font-family: TestFont; src: url(font.otf); font-style: italic; }
    @font-face { font-family: TestFont; src: url(font.otf); font-stretch: condensed; }
    @font-face { font-family: TestFont; src: url(font.otf); }
  )",
                                                                     disabled);
  ASSERT_EQ(sheet.fontFaces().size(), 4u);
  Registry registry;
  FontManager manager(registry);
  const css::FontFace embedded = MakeEmbeddedFace("TestFont");
  for (css::FontFace face : sheet.fontFaces()) {
    face.sources = embedded.sources;
    manager.addFontFace(face);
  }
  const std::array<FontHandle, 4> handles = {
      manager.findFont("TestFont", 700, 0, 5), manager.findFont("TestFont", 400, 1, 5),
      manager.findFont("TestFont", 400, 0, 3), manager.findFont("TestFont", 400, 0, 5)};
  for (std::size_t i = 0; i < handles.size(); ++i) {
    ASSERT_TRUE(static_cast<bool>(handles[i]));
    for (std::size_t j = 0; j < i; ++j) {
      EXPECT_NE(handles[i], handles[j]);
    }
  }
  // Re-announcing the same stylesheet must retain the selected identities.
  for (css::FontFace face : sheet.fontFaces()) {
    face.sources = embedded.sources;
    manager.addFontFace(face);
  }
  EXPECT_EQ(manager.findFont("TestFont", 700, 0, 5), handles[0]);
  EXPECT_EQ(manager.findFont("TestFont", 400, 1, 5), handles[1]);
  EXPECT_EQ(manager.findFont("TestFont", 400, 0, 3), handles[2]);
  EXPECT_EQ(manager.findFont("TestFont", 400, 0, 5), handles[3]);
}

TEST(FontManagerTest, UnquotedMultiWordFontFaceSelectsDocumentFont) {
  ParseWarningSink disabled = ParseWarningSink::Disabled();
  const css::Stylesheet sheet = css::parser::StylesheetParser::Parse(R"(
    @font-face { font-family: Noto Sans; src: url(noto.otf); }
  )",
                                                                     disabled);
  ASSERT_THAT(sheet.fontFaces(), testing::SizeIs(1));
  EXPECT_EQ(sheet.fontFaces()[0].familyName, "Noto Sans");

  Registry registry;
  FontManager manager(registry);
  css::FontFace face = sheet.fontFaces()[0];
  face.sources = MakeEmbeddedFace("Noto Sans").sources;
  manager.addFontFace(face);

  const FontHandle fallback = manager.fallbackFont();
  const FontHandle selected = manager.findFont("Noto Sans");
  ASSERT_TRUE(static_cast<bool>(selected));
  EXPECT_NE(selected, fallback);
  const FontHandle firstWordOnly = manager.findFont("Noto");
  EXPECT_EQ(firstWordOnly, fallback);
}

/// A declaration that differs only in a matching descriptor selects a different face, so it must
/// take its own entity rather than colliding with the family's existing one.
TEST(FontManagerTest, ParsedWeightRangesSelectInclusiveFacesAndKeepIdentities) {
  ParseWarningSink disabled = ParseWarningSink::Disabled();
  const css::Stylesheet sheet = css::parser::StylesheetParser::Parse(R"(
    @font-face { font-family: TestFont; src: url(font.otf); font-weight: 100 300; }
    @font-face { font-family: TestFont; src: url(font.otf); font-weight: 500 900; }
  )",
                                                                     disabled);
  ASSERT_THAT(sheet.fontFaces(), testing::SizeIs(2));
  Registry registry;
  FontManager manager(registry);
  const css::FontFace embedded = MakeEmbeddedFace("TestFont");
  for (css::FontFace face : sheet.fontFaces()) {
    face.sources = embedded.sources;
    manager.addFontFace(face);
  }
  const FontHandle light = manager.findFont("TestFont", 100);
  const FontHandle heavy = manager.findFont("TestFont", 900);
  ASSERT_THAT(static_cast<bool>(light), testing::IsTrue());
  ASSERT_THAT(static_cast<bool>(heavy), testing::IsTrue());
  EXPECT_THAT(light, testing::Ne(heavy));
  for (const int weight : {100, 200, 300}) {
    EXPECT_THAT(manager.findFont("TestFont", weight), testing::Eq(light));
  }
  for (const int weight : {500, 700, 900}) {
    EXPECT_THAT(manager.findFont("TestFont", weight), testing::Eq(heavy));
  }
  for (css::FontFace face : sheet.fontFaces()) {
    face.sources = embedded.sources;
    manager.addFontFace(face);
  }
  EXPECT_THAT(manager.findFont("TestFont", 200), testing::Eq(light));
  EXPECT_THAT(manager.findFont("TestFont", 700), testing::Eq(heavy));
}

TEST(FontManagerTest, ParsedWidthRangesSelectInclusiveFaces) {
  ParseWarningSink disabled = ParseWarningSink::Disabled();
  const css::Stylesheet sheet = css::parser::StylesheetParser::Parse(R"(
    @font-face { font-family: TestFont; src: url(font.otf); font-stretch: 50% 87.5%; }
    @font-face { font-family: TestFont; src: url(font.otf); font-stretch: 112.5% 200%; }
  )",
                                                                     disabled);
  ASSERT_THAT(sheet.fontFaces(), testing::SizeIs(2));
  Registry registry;
  FontManager manager(registry);
  const css::FontFace embedded = MakeEmbeddedFace("TestFont");
  for (css::FontFace face : sheet.fontFaces()) {
    face.sources = embedded.sources;
    manager.addFontFace(face);
  }
  const FontHandle narrow = manager.findFont("TestFont", 400, 0, 1);
  const FontHandle wide = manager.findFont("TestFont", 400, 0, 9);
  ASSERT_THAT(static_cast<bool>(narrow), testing::IsTrue());
  ASSERT_THAT(static_cast<bool>(wide), testing::IsTrue());
  EXPECT_THAT(narrow, testing::Ne(wide));
  for (const int width : {1, 2, 3, 4}) {
    EXPECT_THAT(manager.findFont("TestFont", 400, 0, width), testing::Eq(narrow));
  }
  for (const int width : {6, 7, 8, 9}) {
    EXPECT_THAT(manager.findFont("TestFont", 400, 0, width), testing::Eq(wide));
  }
}

TEST(FontManagerTest, NumericWidthDistancePrecedesWeight) {
  ParseWarningSink disabled = ParseWarningSink::Disabled();
  const css::Stylesheet sheet = css::parser::StylesheetParser::Parse(R"(
    @font-face { font-family: TestFont; src: url(font.otf);
      font-stretch: 140%; font-weight: 900; }
    @font-face { font-family: TestFont; src: url(font.otf);
      font-stretch: 145%; font-weight: 400; }
  )",
                                                                     disabled);
  ASSERT_THAT(sheet.fontFaces(), testing::SizeIs(2));
  Registry registry;
  FontManager manager(registry);
  const css::FontFace embedded = MakeEmbeddedFace("TestFont");
  css::FontFace nearest = sheet.fontFaces()[0];
  nearest.sources = embedded.sources;
  manager.addFontFace(nearest);
  const FontHandle expected = manager.findFont("TestFont", 900, 0, 7);
  ASSERT_THAT(static_cast<bool>(expected), testing::IsTrue());
  css::FontFace other = sheet.fontFaces()[1];
  other.sources = embedded.sources;
  manager.addFontFace(other);
  EXPECT_THAT(manager.findFont("TestFont", 400, 0, 7), testing::Eq(expected));
}

TEST(FontManagerTest, OverlappingWidthRangesSelectLatestAndRetainIdentity) {
  Registry registry;
  FontManager manager(registry);
  css::FontFace outer = MakeEmbeddedFace("TestFont");
  outer.fontStretchPercentRange = std::pair{50.0, 200.0};
  manager.addFontFace(outer);
  const FontHandle outerHandle = manager.findFont("TestFont", 400, 0, 1);
  ASSERT_THAT(static_cast<bool>(outerHandle), testing::IsTrue());
  css::FontFace inner = outer;
  inner.fontStretchPercentRange = std::pair{75.0, 125.0};
  manager.addFontFace(inner);
  const FontHandle innerHandle = manager.findFont("TestFont", 400, 0, 5);
  ASSERT_THAT(static_cast<bool>(innerHandle), testing::IsTrue());
  EXPECT_THAT(innerHandle, testing::Ne(outerHandle));
  EXPECT_THAT(manager.findFont("TestFont", 400, 0, 3), testing::Eq(innerHandle));
  EXPECT_THAT(manager.findFont("TestFont", 400, 0, 7), testing::Eq(innerHandle));
  EXPECT_THAT(manager.findFont("TestFont", 400, 0, 9), testing::Eq(outerHandle));
  manager.addFontFace(inner);
  EXPECT_THAT(manager.findFont("TestFont", 400, 0, 5), testing::Eq(innerHandle));
}

TEST(FontManagerTest, WidthPercentagesFollowDirectionalFallback) {
  struct Case {
    int requested;
    double preferred;
    double other;
  };
  const std::array<Case, 2> cases = {{{5, 90, 101}, {7, 150, 124}}};
  for (const auto& value : cases) {
    SCOPED_TRACE(value.requested);
    Registry registry;
    FontManager manager(registry);
    css::FontFace preferred = MakeEmbeddedFace("TestFont");
    preferred.fontStretchPercentRange = std::pair{value.preferred, value.preferred};
    manager.addFontFace(preferred);
    const FontHandle expected = manager.findFont("TestFont", 400, 0, value.requested);
    ASSERT_THAT(static_cast<bool>(expected), testing::IsTrue());
    css::FontFace other = preferred;
    other.fontStretchPercentRange = std::pair{value.other, value.other};
    manager.addFontFace(other);
    EXPECT_THAT(manager.findFont("TestFont", 400, 0, value.requested), testing::Eq(expected));
  }
}

TEST(FontManagerTest, WidthRankPreservesTinyEndpointOrdering) {
  for (const int requested : {5, 7}) {
    SCOPED_TRACE(requested);
    Registry registry;
    FontManager manager(registry);
    css::FontFace closer = MakeEmbeddedFace("TestFont");
    closer.fontStretchPercentRange = std::pair{1e-200, 1e-200};
    manager.addFontFace(closer);
    const FontHandle expected = manager.findFont("TestFont", 400, 0, requested);
    ASSERT_THAT(static_cast<bool>(expected), testing::IsTrue());
    css::FontFace farther = closer;
    farther.fontStretchPercentRange = std::pair{0.0, 0.0};
    manager.addFontFace(farther);
    EXPECT_THAT(manager.findFont("TestFont", 400, 0, requested), testing::Eq(expected));
  }
}

TEST(FontManagerTest, PublicWidthRequestsClampBeforeProviderLookup) {
  Registry registry;
  FontManager manager(registry);
  VariantFontProvider provider("ProviderFamily");
  manager.setFontProvider(&provider);
  const FontHandle narrow =
      manager.findFont("ProviderFamily", 400, 0, std::numeric_limits<int>::min());
  const FontHandle wide =
      manager.findFont("ProviderFamily", 400, 0, std::numeric_limits<int>::max());
  ASSERT_THAT(static_cast<bool>(narrow), testing::IsTrue());
  ASSERT_THAT(static_cast<bool>(wide), testing::IsTrue());
  EXPECT_THAT(manager.fontData(narrow).size(),
              testing::Eq(VariantFontProvider::SizeFor(
                  FontFaceRequest{.stretch = FontStretch::UltraCondensed})));
  EXPECT_THAT(manager.fontData(wide).size(),
              testing::Eq(VariantFontProvider::SizeFor(
                  FontFaceRequest{.stretch = FontStretch::UltraExpanded})));
  EXPECT_THAT(manager.findFont("ProviderFamily", 400, 0, 1), testing::Eq(narrow));
  EXPECT_THAT(manager.findFont("ProviderFamily", 400, 0, 9), testing::Eq(wide));
}

TEST(FontManagerTest, MatchingFiltersWidthBeforeStyle) {
  Registry registry;
  FontManager manager(registry);
  css::FontFace exactWidth = MakeEmbeddedFace("TestFont");
  exactWidth.fontStyle = 1;
  manager.addFontFace(exactWidth);
  const FontHandle expected = manager.findFont("TestFont", 400, 1, 5);
  ASSERT_THAT(static_cast<bool>(expected), testing::IsTrue());
  css::FontFace exactStyle = exactWidth;
  exactStyle.fontStyle = 0;
  exactStyle.fontStretch = 3;
  manager.addFontFace(exactStyle);
  EXPECT_THAT(manager.findFont("TestFont", 400, 0, 5), testing::Eq(expected));
}

TEST(FontManagerTest, NormalWidthSearchPrefersNarrowerFace) {
  Registry registry;
  FontManager manager(registry);
  css::FontFace narrow = MakeEmbeddedFace("TestFont");
  narrow.fontStretch = 4;
  manager.addFontFace(narrow);
  const FontHandle expected = manager.findFont("TestFont", 400, 0, 4);
  ASSERT_THAT(static_cast<bool>(expected), testing::IsTrue());
  css::FontFace wide = narrow;
  wide.fontStretch = 6;
  manager.addFontFace(wide);
  EXPECT_THAT(manager.findFont("TestFont", 400, 0, 5), testing::Eq(expected));
}

TEST(FontManagerTest, WeightFallbackFollowsCssSearchDirection) {
  struct Case {
    int requested;
    int preferred;
    int other;
  };
  const std::array<Case, 4> cases = {
      {{300, 200, 350}, {450, 500, 400}, {500, 400, 600}, {600, 700, 590}}};
  for (const auto& value : cases) {
    SCOPED_TRACE(value.requested);
    Registry registry;
    FontManager manager(registry);
    css::FontFace preferred = MakeEmbeddedFace("TestFont");
    preferred.fontWeight = value.preferred;
    manager.addFontFace(preferred);
    const FontHandle expected = manager.findFont("TestFont", value.preferred);
    ASSERT_THAT(static_cast<bool>(expected), testing::IsTrue());
    css::FontFace other = preferred;
    other.fontWeight = value.other;
    manager.addFontFace(other);
    EXPECT_THAT(manager.findFont("TestFont", value.requested), testing::Eq(expected));
  }
}

TEST(FontManagerTest, PublicWeightRequestsClampBeforeProviderLookup) {
  Registry registry;
  FontManager manager(registry);
  VariantFontProvider provider("ProviderFamily");
  manager.setFontProvider(&provider);
  const FontHandle light = manager.findFont("ProviderFamily", std::numeric_limits<int>::min());
  const FontHandle heavy = manager.findFont("ProviderFamily", std::numeric_limits<int>::max());
  ASSERT_THAT(static_cast<bool>(light), testing::IsTrue());
  ASSERT_THAT(static_cast<bool>(heavy), testing::IsTrue());
  EXPECT_THAT(manager.fontData(light).size(),
              testing::Eq(VariantFontProvider::SizeFor(FontFaceRequest{.weight = 1})));
  EXPECT_THAT(manager.fontData(heavy).size(),
              testing::Eq(VariantFontProvider::SizeFor(FontFaceRequest{.weight = 1000})));
  EXPECT_THAT(manager.findFont("ProviderFamily", 1), testing::Eq(light));
  EXPECT_THAT(manager.findFont("ProviderFamily", 1000), testing::Eq(heavy));
}

TEST(FontManagerTest, OverlappingWeightRangesUseLatestMatchingDeclaration) {
  ParseWarningSink disabled = ParseWarningSink::Disabled();
  const css::Stylesheet sheet = css::parser::StylesheetParser::Parse(R"(
    @font-face { font-family: TestFont; src: url(font.otf); font-weight: 400 800; }
    @font-face { font-family: TestFont; src: url(font.otf); font-weight: 450 700; }
  )",
                                                                     disabled);
  ASSERT_THAT(sheet.fontFaces(), testing::SizeIs(2));
  Registry registry;
  FontManager manager(registry);
  const css::FontFace embedded = MakeEmbeddedFace("TestFont");
  for (css::FontFace face : sheet.fontFaces()) {
    face.sources = embedded.sources;
    manager.addFontFace(face);
  }
  const FontHandle outer = manager.findFont("TestFont", 800);
  const FontHandle inner = manager.findFont("TestFont", 500);
  ASSERT_THAT(static_cast<bool>(outer), testing::IsTrue());
  ASSERT_THAT(static_cast<bool>(inner), testing::IsTrue());
  EXPECT_THAT(outer, testing::Ne(inner));
  EXPECT_THAT(manager.findFont("TestFont", 450), testing::Eq(inner));
  EXPECT_THAT(manager.findFont("TestFont", 700), testing::Eq(inner));
}

TEST(FontManagerTest, FontFacesDifferingOnlyByWeightTakeSeparateIdentities) {
  Registry registry;
  FontManager mgr(registry);

  auto sharedPayload = std::make_shared<const std::vector<uint8_t>>(
      embedded::kPublicSansMediumOtf.begin(), embedded::kPublicSansMediumOtf.end());

  css::FontFace regular;
  regular.familyName = RcString("TestFont");
  css::FontFaceSource regularSource;
  regularSource.kind = css::FontFaceSource::Kind::Data;
  regularSource.payload = sharedPayload;
  regular.sources.push_back(regularSource);
  mgr.addFontFace(regular);

  css::FontFace bold = regular;
  bold.fontWeight = 700;
  mgr.addFontFace(bold);

  const FontHandle regularHandle = mgr.findFont("TestFont", 400);
  const FontHandle boldHandle = mgr.findFont("TestFont", 700);
  ASSERT_TRUE(static_cast<bool>(regularHandle));
  ASSERT_TRUE(static_cast<bool>(boldHandle));
  EXPECT_NE(regularHandle, boldHandle);
}

/// A provider answers per requested face, so the memo that keeps provider fonts on one identity is
/// keyed on the whole request. The same request has to keep resolving to the same entity across
/// recomputes and across a dropped resolution cache, or every downstream cache keyed on the font
/// handle is thrown away on an unrelated document change. A DIFFERENT request is a different
/// question and may resolve elsewhere; what it must never do is receive another face's bytes.
TEST(FontManagerTest, ProviderRequestKeepsOneIdentityAcrossStylesAndCacheDrops) {
  Registry registry;
  FontManager mgr(registry);

  VariantFontProvider provider("ProviderFamily");
  mgr.setFontProvider(&provider);

  const FontHandle regular = mgr.findFont("ProviderFamily");
  ASSERT_TRUE(static_cast<bool>(regular));
  EXPECT_EQ(provider.loadCalls, 1);
  EXPECT_EQ(mgr.fontData(regular).size(), VariantFontProvider::SizeFor(FontFaceRequest{}));

  // The same request, repeated: one identity, no second load.
  EXPECT_EQ(mgr.findFont("ProviderFamily"), regular);
  EXPECT_EQ(provider.loadCalls, 1);

  // Different faces of the same family are different questions. They may take their own entities,
  // and each must carry the bytes the provider returned for that face rather than the first
  // face's, which is what a family-keyed memo would hand back.
  const FontFaceRequest boldRequest{.weight = 700};
  const FontHandle bold = mgr.findFont("ProviderFamily", boldRequest.weight);
  ASSERT_TRUE(static_cast<bool>(bold));
  EXPECT_EQ(mgr.fontData(bold).size(), VariantFontProvider::SizeFor(boldRequest))
      << "The bold request was served another face's bytes.";

  const FontFaceRequest italicRequest{.weight = 400, .style = FontStyle::Italic};
  const FontHandle italic =
      mgr.findFont("ProviderFamily", italicRequest.weight, static_cast<int>(italicRequest.style),
                   static_cast<int>(italicRequest.stretch));
  ASSERT_TRUE(static_cast<bool>(italic));
  EXPECT_EQ(mgr.fontData(italic).size(), VariantFontProvider::SizeFor(italicRequest))
      << "The italic request was served another face's bytes.";

  // Registering an unrelated declaration drops the resolution cache, because a new rule can
  // outrank an earlier answer. Every request's identity must survive that unchanged.
  css::FontFace unrelated;
  unrelated.familyName = RcString("SomeOtherFamily");
  mgr.addFontFace(unrelated);

  const int loadsBeforeCacheDrop = provider.loadCalls;
  EXPECT_EQ(mgr.findFont("ProviderFamily"), regular);
  EXPECT_EQ(mgr.findFont("ProviderFamily", boldRequest.weight), bold);
  EXPECT_EQ(
      mgr.findFont("ProviderFamily", italicRequest.weight, static_cast<int>(italicRequest.style),
                   static_cast<int>(italicRequest.stretch)),
      italic);
  EXPECT_EQ(provider.loadCalls, loadsBeforeCacheDrop)
      << "A dropped resolution cache re-loaded fonts the provider memo already held.";
}

/// Two providers may answer the same request with different bytes, so attaching a different one
/// abandons everything resolved through the old one, including the repeat of an identical query.
TEST(FontManagerTest, SwappingProviderAbandonsWhatThePreviousOneResolved) {
  Registry registry;
  FontManager mgr(registry);

  FakeFontProvider first({"ProviderFamily"});
  mgr.setFontProvider(&first);
  const FontHandle fromFirst = mgr.findFont("ProviderFamily");
  ASSERT_TRUE(static_cast<bool>(fromFirst));
  EXPECT_EQ(first.loadCalls, 1);

  FakeFontProvider second({"ProviderFamily"});
  mgr.setFontProvider(&second);

  const FontHandle fromSecond = mgr.findFont("ProviderFamily");
  ASSERT_TRUE(static_cast<bool>(fromSecond));
  EXPECT_NE(fromSecond, fromFirst) << "The new provider's family kept the old provider's font.";
  EXPECT_EQ(second.loadCalls, 1);

  // Re-attaching the same provider is not a change and must not throw away its resolutions.
  mgr.setFontProvider(&second);
  EXPECT_EQ(mgr.findFont("ProviderFamily"), fromSecond);
  EXPECT_EQ(second.loadCalls, 1);
}

/// A face that matches the family but cannot be loaded resolves to the fallback for now. That
/// answer must not stick: the failure can be a full font budget, which a later release undoes, and
/// a stuck answer would leave the document rendering in the wrong font forever.
TEST(FontManagerTest, FallbackForAnUnloadableFaceIsRetriedRatherThanCached) {
  Registry registry;
  const std::vector<uint8_t> data(embedded::kPublicSansMediumOtf.begin(),
                                  embedded::kPublicSansMediumOtf.end());
  const size_t charge = RetainedCharge(data);
  // Room for two fonts: the fallback, and one filler that is released later to make room. The
  // fallback has to survive that release, or the cached answer would be dropped for being stale
  // rather than for being provisional, and this would not be testing the retry at all.
  FontManager mgr(registry, charge * 2);

  css::FontFace face;
  face.familyName = RcString("TestFont");
  css::FontFaceSource source;
  source.kind = css::FontFaceSource::Kind::Data;
  source.payload = std::make_shared<const std::vector<uint8_t>>(data.begin(), data.end());
  face.sources.push_back(std::move(source));
  mgr.addFontFace(face);

  const FontHandle fallback = mgr.fallbackFont();
  ASSERT_TRUE(static_cast<bool>(fallback));
  const FontHandle filler = mgr.loadFontData(data);
  ASSERT_TRUE(static_cast<bool>(filler));
  ASSERT_EQ(mgr.numLoadedFonts(), 2u) << "The budget is not full, so the load below would succeed.";

  EXPECT_EQ(mgr.findFont("TestFont"), fallback) << "The budget was full, so the face cannot load.";

  // Free the budget, leaving the fallback entity alive, and ask again. The face must now load
  // rather than replay the answer that stood in for it.
  registry.destroy(filler.entity());
  ASSERT_TRUE(registry.valid(fallback.entity()));
  const FontHandle loaded = mgr.findFont("TestFont");
  ASSERT_TRUE(static_cast<bool>(loaded));
  EXPECT_NE(loaded, fallback);
  EXPECT_EQ(mgr.numLoadedFonts(), 2u);
}

namespace {

/// The registered rules' family names in declaration order, as strings for readable failures.
std::vector<std::string> DeclaredFamilies(const FontManager& manager) {
  std::vector<std::string> families;
  for (const RcString& family : manager.faceFamilyNamesInDeclarationOrder()) {
    families.emplace_back(family);
  }
  return families;
}

}  // namespace

/// Coverage fallback tries the registered faces in this order, so it follows declaration order and
/// does not depend on how the registry stores the rules.
TEST(FontManagerTest, FaceFamilyNamesEnumerateInDeclarationOrder) {
  Registry registry;
  FontManager manager(registry);
  for (const std::string_view family : {"Alpha", "Bravo", "Charlie"}) {
    manager.addFontFace(MakeEmbeddedFace(family));
  }

  EXPECT_THAT(DeclaredFamilies(manager), testing::ElementsAre("Alpha", "Bravo", "Charlie"));
}

/// Each manager numbers its own registrations, so a second manager on the same registry repeats the
/// first manager's sequence numbers. The order stays total: equal numbers sort by entity
/// identifier.
TEST(FontManagerTest, FaceFamilyNamesBreakSequenceTiesByEntity) {
  Registry registry;
  FontManager first(registry);
  first.addFontFace(MakeEmbeddedFace("Alpha"));
  first.addFontFace(MakeEmbeddedFace("Bravo"));
  FontManager second(registry);
  second.addFontFace(MakeEmbeddedFace("Charlie"));

  // Alpha and Charlie both carry sequence 0; Alpha has the lower entity identifier in this fresh
  // registry.
  const auto expected = testing::ElementsAre("Alpha", "Charlie", "Bravo");
  EXPECT_THAT(DeclaredFamilies(first), expected);
  EXPECT_THAT(DeclaredFamilies(second), expected);
}

/// Equally good faces resolve to the one declared last (CSS Fonts: a later `@font-face` wins).
/// The two declarations here carry different bytes, so the assertion names which one won rather
/// than only that the answer held still. Deduplication must not disturb the order either, so a
/// re-announced early declaration stays early rather than jumping ahead of later ones.
TEST(FontManagerTest, TiedFacesResolveToTheLastDeclared) {
  Registry registry;
  FontManager mgr(registry);

  const std::vector<uint8_t> earlyBytes(embedded::kPublicSansMediumOtf.begin(),
                                        embedded::kPublicSansMediumOtf.end());
  // Trailing padding after the last table leaves a valid sfnt with a distinguishable byte count,
  // so the loaded font says which declaration produced it.
  std::vector<uint8_t> lateBytes = earlyBytes;
  lateBytes.resize(lateBytes.size() + 17, 0);
  ASSERT_NE(earlyBytes.size(), lateBytes.size());

  // Two declarations for one family that score identically for a plain lookup: same family,
  // weight, style, and stretch, differing only in the bytes they carry.
  css::FontFace early;
  early.familyName = RcString("TestFont");
  css::FontFaceSource earlySource;
  earlySource.kind = css::FontFaceSource::Kind::Data;
  earlySource.payload =
      std::make_shared<const std::vector<uint8_t>>(earlyBytes.begin(), earlyBytes.end());
  early.sources.push_back(std::move(earlySource));

  css::FontFace late;
  late.familyName = RcString("TestFont");
  css::FontFaceSource lateSource;
  lateSource.kind = css::FontFaceSource::Kind::Data;
  lateSource.payload =
      std::make_shared<const std::vector<uint8_t>>(lateBytes.begin(), lateBytes.end());
  late.sources.push_back(std::move(lateSource));

  mgr.addFontFace(early);
  mgr.addFontFace(late);

  const FontHandle winner = mgr.findFont("TestFont");
  ASSERT_TRUE(static_cast<bool>(winner));
  EXPECT_EQ(mgr.fontData(winner).size(), lateBytes.size())
      << "The earlier declaration won the tie; CSS resolves a tie to the last one declared.";

  // Re-announce the whole set the way a style recompute does, repeatedly. Each round also brings
  // one genuinely new declaration, which drops the resolution cache and forces the tie to be
  // decided again rather than replayed.
  for (int recompute = 0; recompute < 5; ++recompute) {
    mgr.addFontFace(early);
    mgr.addFontFace(late);

    css::FontFace unrelated;
    unrelated.familyName = RcString("Unrelated" + std::to_string(recompute));
    mgr.addFontFace(unrelated);

    EXPECT_EQ(mgr.findFont("TestFont"), winner)
        << "The tie between two equally good faces moved at recompute " << recompute;
    EXPECT_EQ(mgr.fontData(mgr.findFont("TestFont")).size(), lateBytes.size())
        << "The tie stopped resolving to the last declaration at recompute " << recompute;
  }
}

/// The provider path needs the same retry the document-face path gets. A provider face whose bytes
/// cannot be stored right now (a full aggregate budget is enough on its own) resolves to the
/// fallback for the moment, and caching that would leave that request on the wrong font for the
/// rest of the manager's life even after the budget frees up.
TEST(FontManagerTest, FallbackForAnUnstorableProviderFaceIsRetriedRatherThanCached) {
  Registry registry;
  const std::vector<uint8_t> data(embedded::kPublicSansMediumOtf.begin(),
                                  embedded::kPublicSansMediumOtf.end());
  const size_t charge = RetainedCharge(data);
  // Room for two fonts, as above: the fallback must outlive the release that makes room, or the
  // second lookup would miss the cache because its entry went stale rather than because the answer
  // was provisional.
  FontManager mgr(registry, charge * 2);

  FakeFontProvider provider({"ProviderFamily"});
  mgr.setFontProvider(&provider);

  const FontHandle fallback = mgr.fallbackFont();
  ASSERT_TRUE(static_cast<bool>(fallback));
  const FontHandle filler = mgr.loadFontData(data);
  ASSERT_TRUE(static_cast<bool>(filler));
  ASSERT_EQ(mgr.numLoadedFonts(), 2u);

  EXPECT_EQ(mgr.findFont("ProviderFamily"), fallback)
      << "The budget was full, so the provider's bytes cannot be stored.";

  // Free the budget, leaving the fallback entity alive, and ask again. The provider's font must
  // now load rather than replay the answer that stood in for it.
  registry.destroy(filler.entity());
  ASSERT_TRUE(registry.valid(fallback.entity()));
  const FontHandle loaded = mgr.findFont("ProviderFamily");
  ASSERT_TRUE(static_cast<bool>(loaded));
  EXPECT_NE(loaded, fallback);
  EXPECT_EQ(mgr.numLoadedFonts(), 2u);
  EXPECT_FALSE(mgr.fontData(loaded).empty());
}

TEST(FontManagerTest, AllowsAttachingAndRemovingCustomCacheComponents) {
  Registry registry;
  FontManager mgr(registry);

  const FontHandle handle = mgr.fallbackFont();
  ASSERT_TRUE(static_cast<bool>(handle));
  EXPECT_EQ(registry.try_get<TestCacheComponent>(handle.entity()), nullptr);

  auto& component = registry.emplace<TestCacheComponent>(handle.entity());
  component.value = 42;

  const auto* cached = registry.try_get<TestCacheComponent>(handle.entity());
  ASSERT_NE(cached, nullptr);
  EXPECT_EQ(cached->value, 42);

  EXPECT_EQ(registry.remove<TestCacheComponent>(handle.entity()), 1u);
  EXPECT_EQ(registry.try_get<TestCacheComponent>(handle.entity()), nullptr);
}

TEST(FontManagerTest, ProviderResolvesFamilyMissingFromFontFaces) {
  Registry registry;
  FontManager mgr(registry);

  FakeFontProvider provider({"ProviderFamily"});
  mgr.setFontProvider(&provider);

  const FontHandle handle = mgr.findFont("ProviderFamily");
  ASSERT_TRUE(static_cast<bool>(handle));
  EXPECT_TRUE(mgr.isTrustedFont(handle));
  // Resolved through the provider, not the Public Sans fallback entity.
  EXPECT_NE(handle, mgr.fallbackFont());
  EXPECT_EQ(provider.loadCalls, 1);
  EXPECT_FALSE(mgr.fontData(handle).empty());
}

TEST(FontManagerTest, FontFaceTakesPrecedenceOverProvider) {
  Registry registry;
  FontManager mgr(registry);

  // Both a document @font-face and the provider claim "Shared".
  css::FontFace face;
  face.familyName = RcString("Shared");
  css::FontFaceSource source;
  source.kind = css::FontFaceSource::Kind::Data;
  source.payload = std::make_shared<const std::vector<uint8_t>>(
      embedded::kPublicSansMediumOtf.begin(), embedded::kPublicSansMediumOtf.end());
  face.sources.push_back(std::move(source));
  mgr.addFontFace(face);

  FakeFontProvider provider({"Shared"});
  mgr.setFontProvider(&provider);

  const FontHandle handle = mgr.findFont("Shared");
  ASSERT_TRUE(static_cast<bool>(handle));
  EXPECT_NE(handle, mgr.fallbackFont());
  // The @font-face satisfied the lookup, so the provider was never consulted.
  EXPECT_EQ(provider.loadCalls, 0);
}

TEST(FontManagerTest, FallsBackToPublicSansWhenProviderLacksFamily) {
  Registry registry;
  FontManager mgr(registry);

  FakeFontProvider provider({"ProviderFamily"});
  mgr.setFontProvider(&provider);

  const FontHandle handle = mgr.findFont("SomethingElse");
  EXPECT_TRUE(static_cast<bool>(handle));
  EXPECT_EQ(handle, mgr.fallbackFont());
  EXPECT_EQ(provider.loadCalls, 0);
}

// Regression: a family is a set of faces, so the provider needs the requested weight/style/stretch
// to pick one. Dropping them here is what makes `font-weight: bold` render as regular for every
// catalog-resolved family.
TEST(FontManagerTest, ProviderReceivesTheRequestedFace) {
  Registry registry;
  FontManager mgr(registry);
  FakeFontProvider provider({"ProviderFamily"});
  mgr.setFontProvider(&provider);

  (void)mgr.findFont("ProviderFamily", 700, static_cast<int>(FontStyle::Italic),
                     static_cast<int>(FontStretch::Condensed));

  EXPECT_THAT(provider.lastRequest,
              Eq(FontFaceRequest{
                  .weight = 700, .style = FontStyle::Italic, .stretch = FontStretch::Condensed}));
}

// Faces are cached per requested face, not per family, so a later bold lookup is not served the
// regular face out of the cache.
TEST(FontManagerTest, ProviderIsConsultedOncePerRequestedFace) {
  Registry registry;
  FontManager mgr(registry);
  FakeFontProvider provider({"ProviderFamily"});
  mgr.setFontProvider(&provider);

  (void)mgr.findFont("ProviderFamily", 400);
  (void)mgr.findFont("ProviderFamily", 400);
  EXPECT_EQ(provider.loadCalls, 1);

  (void)mgr.findFont("ProviderFamily", 700);
  EXPECT_EQ(provider.loadCalls, 2);
  EXPECT_THAT(provider.lastRequest.weight, Eq(700));
}

TEST(FontManagerTest, DefaultProviderAdoptedByNewInstances) {
  FakeFontProvider provider({"ProviderFamily"});
  FontManager::SetDefaultFontProvider(&provider);

  {
    Registry registry;
    FontManager mgr(registry);
    const FontHandle handle = mgr.findFont("ProviderFamily");
    EXPECT_TRUE(static_cast<bool>(handle));
    EXPECT_NE(handle, mgr.fallbackFont());
  }

  // Reset so the global does not leak into other tests.
  FontManager::SetDefaultFontProvider(nullptr);
  EXPECT_EQ(FontManager::DefaultFontProvider(), nullptr);
}

TEST(FontManagerTest, LoadWoff2Data) {
  DONNER_SKIP_UNLESS_WOFF2_BUILT_IN();
  Registry registry;
  FontManager mgr(registry);

  std::vector<uint8_t> woff2Data = readFile("donner/base/fonts/testdata/valid-001.woff2");
  ASSERT_FALSE(woff2Data.empty()) << "Could not read WOFF2 test file";

  FontHandle handle = mgr.loadFontData(woff2Data);
  EXPECT_TRUE(static_cast<bool>(handle));
  EXPECT_FALSE(mgr.fontData(handle).empty());
}

/// A face with one source that holds \p data.
css::FontFace MakeDataFace(std::string_view familyName, std::vector<uint8_t> data) {
  css::FontFace face;
  face.familyName = RcString(familyName);
  css::FontFaceSource& source = face.sources.emplace_back();
  source.kind = css::FontFaceSource::Kind::Data;
  source.payload = std::make_shared<const std::vector<uint8_t>>(std::move(data));
  return face;
}

TEST(FontManagerTest, CheckedFontIsParsedAndChargedOnce) {
  Registry registry;
  FontManager manager(registry);
  const css::FontFace face =
      MakeDataFace("Checked", readFile("donner/base/fonts/testdata/valid-001.woff"));
  EXPECT_EQ(manager.checkSource(face.sources[0]), FontSourceVerdict::Font);
  EXPECT_EQ(FontManagerTestAccess::CompressedFontDecompressionAttempts(manager), 1u);
  EXPECT_EQ(manager.numLoadedFonts(), 1u);
  const size_t loadedBytes = manager.loadedFontBytes();

  manager.addFontFace(face);
  const FontHandle font = manager.findFont("Checked");
  ASSERT_TRUE(static_cast<bool>(font));
  EXPECT_FALSE(manager.fontData(font).empty());
  EXPECT_EQ(FontManagerTestAccess::CompressedFontDecompressionAttempts(manager), 1u);
  EXPECT_EQ(manager.numLoadedFonts(), 1u);
  EXPECT_EQ(manager.loadedFontBytes(), loadedBytes);
}

TEST(FontManagerTest, CheckingASourceAgainKeepsOneFont) {
  Registry registry;
  FontManager manager(registry);
  css::FontFace face =
      MakeDataFace("Checked", readFile("donner/base/fonts/testdata/valid-001.woff"));
  EXPECT_EQ(manager.checkSource(face.sources[0]), FontSourceVerdict::Font);
  EXPECT_EQ(manager.checkSource(face.sources[0]), FontSourceVerdict::Font);
  EXPECT_EQ(manager.numLoadedFonts(), 1u);
  EXPECT_EQ(FontManagerTestAccess::CompressedFontDecompressionAttempts(manager), 1u);

  // Trusted bytes are validated differently, so the font for untrusted ones does not stand in.
  face.sources[0].trusted = true;
  EXPECT_EQ(manager.checkSource(face.sources[0]), FontSourceVerdict::Font);
  EXPECT_EQ(manager.numLoadedFonts(), 1u);
  EXPECT_EQ(FontManagerTestAccess::CompressedFontDecompressionAttempts(manager), 2u);
}

TEST(FontManagerTest, CheckRejectsDataThatIsNoFont) {
  Registry registry;
  FontManager manager(registry);
  for (const std::vector<uint8_t>& data :
       {std::vector<uint8_t>{}, std::vector<uint8_t>{'t', 'e', 'x', 't', '!'},
        std::vector<uint8_t>{0x77, 0x4F, 0x46, 0x46, 0x00, 0x01, 0x00, 0x00},
        std::vector<uint8_t>{0x00, 0x01, 0x00, 0x00, 0xFF, 0xFF}}) {
    EXPECT_EQ(manager.checkSource(MakeDataFace("Bad", data).sources[0]),
              FontSourceVerdict::NotAFont);
  }
  css::FontFaceSource local;
  local.kind = css::FontFaceSource::Kind::Local;
  local.payload = RcString("Local");
  EXPECT_EQ(manager.checkSource(local), FontSourceVerdict::NotAFont);
  EXPECT_EQ(manager.numLoadedFonts(), 0u);
}

TEST(FontManagerTest, CheckAcceptsWoff2OnlyIfBuiltIn) {
  Registry registry;
  FontManager manager(registry);
  const css::FontFace face =
      MakeDataFace("Woff2", readFile("donner/base/fonts/testdata/valid-001.woff2"));
  EXPECT_EQ(manager.checkSource(face.sources[0]),
            IsWoff2BuiltIn() ? FontSourceVerdict::Font : FontSourceVerdict::NotAFont);
}

TEST(FontManagerTest, CheckedFontsYieldTheBudgetToUsedFaces) {
  Registry registry;
  FontManager manager(registry, FontManager::kDefaultMaximumLoadedFontBytes, 2);
  const css::FontFace unusedA = MakeEmbeddedFace("UnusedA");
  const css::FontFace unusedB = MakeEmbeddedFace("UnusedB");
  EXPECT_EQ(manager.checkSource(unusedA.sources[0]), FontSourceVerdict::Font);
  EXPECT_EQ(manager.checkSource(unusedB.sources[0]), FontSourceVerdict::Font);
  manager.addFontFace(unusedA);
  manager.addFontFace(unusedB);
  manager.addFontFace(MakeEmbeddedFace("Used"));
  const FontHandle used = manager.findFont("Used");
  ASSERT_TRUE(static_cast<bool>(used));
  EXPECT_FALSE(manager.fontData(used).empty());
  EXPECT_EQ(manager.numLoadedFonts(), 1u);

  // The released font is parsed again when text uses it.
  const FontHandle released = manager.findFont("UnusedA");
  ASSERT_TRUE(static_cast<bool>(released));
  EXPECT_NE(released, used);
  EXPECT_EQ(manager.numLoadedFonts(), 2u);
}

TEST(FontManagerTest, CheckedFontsYieldTheBudgetToLentFaces) {
  Registry registry;
  FontManager manager(registry, FontManager::kDefaultMaximumLoadedFontBytes, 1);
  EXPECT_EQ(manager.checkSource(MakeEmbeddedFace("Unused").sources[0]), FontSourceVerdict::Font);
  const css::FontFace faces[] = {MakeEmbeddedFace("Lent")};
  manager.setHostFontOverlay(FontManager::HostFontOverlay::Make(faces, nullptr));
  const FontHandle lent = manager.findFont("Lent");
  ASSERT_TRUE(static_cast<bool>(lent));
  EXPECT_FALSE(manager.fontData(lent).empty());
}

TEST(FontManagerTest, CheckIsUnknownIfUsedFontsFillTheBudget) {
  Registry registry;
  FontManager manager(registry, FontManager::kDefaultMaximumLoadedFontBytes, 1);
  manager.addFontFace(MakeEmbeddedFace("Used"));
  const FontHandle used = manager.findFont("Used");
  ASSERT_TRUE(static_cast<bool>(used));
  EXPECT_EQ(manager.checkSource(MakeEmbeddedFace("Next").sources[0]), FontSourceVerdict::Unknown);
  EXPECT_FALSE(manager.fontData(used).empty());
}

TEST(FontManagerTest, ChecksDoNotSpendTheValidationWorkOfUsedFaces) {
  const std::vector<uint8_t> cff(embedded::kPublicSansMediumOtf.begin(),
                                 embedded::kPublicSansMediumOtf.end());
  size_t fontWork = 0;
  {
    Registry registry;
    FontManager manager(registry);
    ASSERT_TRUE(static_cast<bool>(manager.loadFontData(cff)));
    fontWork = manager.fontValidationWork();
    ASSERT_GT(fontWork, 0u);
  }

  Registry registry;
  FontManager manager(registry, FontManager::kDefaultMaximumLoadedFontBytes,
                      FontManager::kDefaultMaximumLoadedFonts, fontWork);
  const css::FontFace unused = MakeDataFace("Unused", cff);
  const css::FontFace used = MakeDataFace("Used", cff);
  EXPECT_EQ(manager.checkSource(unused.sources[0]), FontSourceVerdict::Font);
  EXPECT_EQ(manager.fontValidationWork(), 0u);
  EXPECT_EQ(manager.checkSource(used.sources[0]), FontSourceVerdict::Unknown)
      << "the limit for checks is used up";

  manager.addFontFace(used);
  const FontHandle font = manager.findFont("Used");
  ASSERT_TRUE(static_cast<bool>(font));
  EXPECT_EQ(manager.fontData(font).size(), cff.size());
  EXPECT_EQ(manager.fontValidationWork(), fontWork);
}

TEST(FontManagerTest, CheckOrderDoesNotDecideBetweenEqualFaces) {
  Registry registry;
  FontManager manager(registry);
  std::vector<uint8_t> bytes(embedded::kPublicSansMediumOtf.begin(),
                             embedded::kPublicSansMediumOtf.end());
  const css::FontFace early = MakeDataFace("Equal", bytes);
  // Padding after the last table keeps the font valid and tells the two apart.
  bytes.resize(bytes.size() + 17, 0);
  const css::FontFace late = MakeDataFace("Equal", bytes);
  for (const css::FontFace* face : {&late, &early}) {
    EXPECT_EQ(manager.checkSource(face->sources[0]), FontSourceVerdict::Font);
  }
  manager.addFontFace(early);
  manager.addFontFace(late);
  EXPECT_EQ(manager.fontData(manager.findFont("Equal")).size(), bytes.size());
}

TEST(FontManagerTest, RegisteredFamilyAvailabilityNeverConsultsTheProvider) {
  Registry registry;
  FontManager manager(registry);
  manager.addFontFace(MakeEmbeddedFace("Registered Family"));
  FakeFontProvider provider({"Provided Family"});
  manager.setFontProvider(&provider);

  // Layout asks once per family per span. A document's own @font-face families are answered from
  // the index, so neither the rules nor the provider are scanned for them however often we ask.
  for (int i = 0; i < 32; ++i) {
    EXPECT_TRUE(manager.hasFamily("Registered Family"));
  }
  EXPECT_THAT(provider.hasFamilyCalls, Eq(0));
}

TEST(FontManagerTest, ResolvedProviderFamilyAvailabilityStopsConsultingTheProvider) {
  Registry registry;
  FontManager manager(registry);
  FakeFontProvider provider({"Provided Family"});
  manager.setFontProvider(&provider);

  // The first availability query has nothing to go on and asks the provider.
  EXPECT_TRUE(manager.hasFamily("Provided Family"));
  EXPECT_THAT(provider.hasFamilyCalls, Eq(1));

  // Resolving the family records the provider's claim, so later spans asking about the same family
  // are answered without going back to it.
  ASSERT_TRUE(static_cast<bool>(manager.findFont("Provided Family")));
  const int afterResolve = provider.hasFamilyCalls;
  for (int i = 0; i < 32; ++i) {
    EXPECT_TRUE(manager.hasFamily("Provided Family"));
    EXPECT_TRUE(manager.hasFamily("provided family"));
  }
  EXPECT_THAT(provider.hasFamilyCalls, Eq(afterResolve));
}

TEST(FontManagerTest, ChangingTheProviderForgetsResolvedFamilyAvailability) {
  Registry registry;
  FontManager manager(registry);
  FakeFontProvider first({"Provided Family"});
  FakeFontProvider second({"Other Family"});

  manager.setFontProvider(&first);
  ASSERT_TRUE(static_cast<bool>(manager.findFont("Provided Family")));
  EXPECT_TRUE(manager.hasFamily("Provided Family"));

  manager.setFontProvider(&second);
  EXPECT_FALSE(manager.hasFamily("Provided Family"));
}

TEST(FontManagerTest, FamilyAvailabilityIsStableAcrossRepeatedQueries) {
  Registry registry;
  FontManager manager(registry);
  FakeFontProvider provider({"Provided Family"});
  manager.setFontProvider(&provider);

  for (int i = 0; i < 8; ++i) {
    EXPECT_TRUE(manager.hasFamily("Provided Family"));
    EXPECT_FALSE(manager.hasFamily("Absent Family"));
  }
}

TEST(FontManagerTest, SecondManagerSeesFacesRegisteredBeforeItWasConstructed) {
  Registry registry;
  FontManager first(registry);
  first.addFontFace(MakeEmbeddedFace("Shared Family"));

  // The index is per instance and seeded at construction, so a manager built afterwards still
  // answers for rules that were already on the registry.
  FontManager second(registry);
  EXPECT_TRUE(second.hasFamily("Shared Family"));
}

TEST(FontManagerTest, ChangingTheProviderReopensFamilyAvailability) {
  Registry registry;
  FontManager manager(registry);
  FakeFontProvider first({"Provided Family"});
  FakeFontProvider second({"Other Family"});

  manager.setFontProvider(&first);
  EXPECT_TRUE(manager.hasFamily("Provided Family"));
  EXPECT_FALSE(manager.hasFamily("Other Family"));

  manager.setFontProvider(&second);
  EXPECT_FALSE(manager.hasFamily("Provided Family"));
  EXPECT_TRUE(manager.hasFamily("Other Family"));
}

TEST(FontManagerTest, RegisteringAFaceMakesItsFamilyAvailableImmediately) {
  Registry registry;
  FontManager manager(registry);

  EXPECT_FALSE(manager.hasFamily("Late Family"));

  manager.addFontFace(MakeEmbeddedFace("Late Family"));

  // The availability index is rebuilt on registration, not left stale from the query above.
  EXPECT_TRUE(manager.hasFamily("Late Family"));
  EXPECT_TRUE(manager.hasFamily("late family"));
}

TEST(FontManagerTest, FamilyAvailabilityResolvesGenericNames) {
  Registry registry;
  FontManager manager(registry);
  manager.addFontFace(MakeEmbeddedFace("Mapped Family"));
  manager.setGenericFamilyMapping("sans-serif", "Mapped Family");

  EXPECT_TRUE(manager.hasFamily("sans-serif"));
  EXPECT_TRUE(manager.hasFamily("SANS-SERIF"));
  EXPECT_FALSE(manager.hasFamily("cursive"));
}

/// A lent host face answers only while lent, after the manager's own rules, and leaves the
/// manager's own answers and revision as they were once the overlay is cleared.
TEST(FontManagerTest, HostFontOverlayLendsFacesOnlyWhileInstalled) {
  Registry hostRegistry;
  FontManager host(hostRegistry);
  host.setGenericFamilyMapping("cursive", "Lent");
  const css::FontFace hostFaces[] = {MakeEmbeddedFace("Lent"), MakeEmbeddedFace("Own")};
  auto overlay = FontManager::HostFontOverlay::Make(hostFaces, &host);
  ASSERT_THAT(overlay, testing::NotNull());

  Registry registry;
  FontManager manager(registry);
  manager.addFontFace(MakeEmbeddedFace("Own"));
  const FontHandle own = manager.findFont("Own");
  const FontHandle fallback = manager.findFont("Lent");
  const uint64_t revision = manager.fontResourceRevision();
  EXPECT_FALSE(manager.hasFamily("Lent"));
  EXPECT_EQ(manager.hostFontKey(), 0u);

  manager.setHostFontOverlay(overlay);
  EXPECT_TRUE(manager.hasFamily("Lent"));
  EXPECT_TRUE(manager.hasFamily("cursive"));
  const FontHandle lent = manager.findFont("Lent");
  EXPECT_NE(lent, fallback);
  EXPECT_EQ(manager.findFont("cursive"), lent);
  EXPECT_EQ(manager.findFont("Own"), own) << "the manager's own rule outranks a lent face";
  // Lending identifies itself by key; the document's own font revision does not move.
  EXPECT_EQ(manager.fontResourceRevision(), revision);
  const uint64_t lentKey = manager.hostFontKey();
  EXPECT_NE(lentKey, 0u);
  EXPECT_EQ(manager.numFaces(), 1u) << "lent faces are not the manager's own rules";

  manager.setHostFontOverlay(nullptr);
  EXPECT_FALSE(manager.hasFamily("Lent"));
  EXPECT_EQ(manager.findFont("Lent"), fallback);
  EXPECT_EQ(manager.hostFontKey(), 0u);
  EXPECT_EQ(manager.fontResourceRevision(), revision);

  // Lending the same content again, from a newly built overlay, reuses the lent set and the
  // loaded face in constant time.
  const size_t rebuilds = manager.hostFontOverlayStats().rebuilds;
  manager.setHostFontOverlay(FontManager::HostFontOverlay::Make(hostFaces, &host));
  EXPECT_EQ(manager.hostFontOverlayStats().rebuilds, rebuilds);
  EXPECT_EQ(manager.findFont("Lent"), lent);
  EXPECT_EQ(manager.hostFontKey(), lentKey);
}

/// Only sources the host already holds as bytes are lent, and a host with nothing to lend lends
/// nothing.
TEST(FontManagerTest, HostFontOverlayLendsOnlyDataSources) {
  css::FontFace urlOnly;
  urlOnly.familyName = RcString("Remote");
  css::FontFaceSource url;
  url.kind = css::FontFaceSource::Kind::Url;
  url.payload = RcString("https://example.invalid/remote.ttf");
  urlOnly.sources.push_back(std::move(url));
  const css::FontFace faces[] = {urlOnly};
  EXPECT_THAT(FontManager::HostFontOverlay::Make(faces, nullptr), testing::IsNull());

  const css::FontFace mixed[] = {urlOnly, MakeEmbeddedFace("Local")};
  const auto overlay = FontManager::HostFontOverlay::Make(mixed, nullptr);
  ASSERT_THAT(overlay, testing::NotNull());
  ASSERT_EQ(overlay->faces.size(), 1u);
  EXPECT_EQ(overlay->faces[0].familyName, RcString("Local"));
}

/// Hosts come and go over a document's lifetime, each with new faces (an editor re-parsing a
/// `data:` font mints a new identity each time), and the newest host's face still resolves.
TEST(FontManagerTest, HostFontOverlayKeepsLendingAfterManyDistinctFaces) {
  Registry registry;
  FontManager manager(registry);
  const FontHandle fallback = manager.fallbackFont();
  for (int i = 0; i < 300; ++i) {
    const std::string family = "Lent" + std::to_string(i);
    const css::FontFace faces[] = {MakeEmbeddedFace(family)};
    manager.setHostFontOverlay(FontManager::HostFontOverlay::Make(faces, nullptr));
    const FontHandle lent = manager.findFont(family);
    ASSERT_TRUE(static_cast<bool>(lent)) << i;
    ASSERT_NE(lent, fallback) << i;
    manager.setHostFontOverlay(nullptr);
  }
  // Lent sets beyond the retention bounds are released with their faces.
  EXPECT_LE(manager.numLoadedFonts(), FontManager::kMaximumRetainedLentFaces + 2);
  EXPECT_GT(manager.hostFontOverlayStats().evictions, 0u);
}

/// Faces a host lent and no longer lends do not keep this document's own face out of its budget.
TEST(FontManagerTest, IdleLentFacesYieldTheBudgetToTheDocumentsOwnFaces) {
  Registry registry;
  FontManager manager(registry, FontManager::kDefaultMaximumLoadedFontBytes, 2);
  const css::FontFace faces[] = {MakeEmbeddedFace("LentA"), MakeEmbeddedFace("LentB")};
  manager.setHostFontOverlay(FontManager::HostFontOverlay::Make(faces, nullptr));
  ASSERT_TRUE(static_cast<bool>(manager.findFont("LentA")));
  ASSERT_TRUE(static_cast<bool>(manager.findFont("LentB")));
  manager.setHostFontOverlay(nullptr);

  manager.addFontFace(MakeEmbeddedFace("Own"));
  const FontHandle own = manager.findFont("Own");
  ASSERT_TRUE(static_cast<bool>(own));
  EXPECT_FALSE(manager.fontData(own).empty());

  // Lending the same content again after its faces were released lends them afresh.
  manager.setHostFontOverlay(FontManager::HostFontOverlay::Make(faces, nullptr));
  EXPECT_TRUE(manager.hasFamily("LentA"));
  EXPECT_TRUE(static_cast<bool>(manager.findFont("LentA")));
}

/// Builds an overlay lending @p count faces named `<prefix><i>`, each with its own payload.
std::shared_ptr<const FontManager::HostFontOverlay> ManyFaceOverlay(const std::string& prefix,
                                                                    int count) {
  std::vector<css::FontFace> faces;
  for (int i = 0; i < count; ++i) {
    faces.push_back(MakeEmbeddedFace(prefix + std::to_string(i)));
  }
  return FontManager::HostFontOverlay::Make(faces, nullptr);
}

/// Releasing an overlay's faces changes its key when it is lent again, and leaves the key of an
/// overlay that kept its faces alone. Two full overlays alternating keep both lent sets.
TEST(FontManagerTest, HostFontKeyChangesOnlyForOverlaysThatLostFaces) {
  Registry registry;
  FontManager manager(registry);
  const auto small = ManyFaceOverlay("Small", 1);
  const auto first = ManyFaceOverlay("First", static_cast<int>(FontManager::kMaximumLentFaces));
  const auto second = ManyFaceOverlay("Second", static_cast<int>(FontManager::kMaximumLentFaces));

  manager.setHostFontOverlay(first);
  const uint64_t firstKey = manager.hostFontKey();
  manager.setHostFontOverlay(second);
  const uint64_t secondKey = manager.hostFontKey();
  const size_t rebuilds = manager.hostFontOverlayStats().rebuilds;
  for (int i = 0; i < 4; ++i) {
    manager.setHostFontOverlay(first);
    EXPECT_EQ(manager.hostFontKey(), firstKey);
    manager.setHostFontOverlay(second);
    EXPECT_EQ(manager.hostFontKey(), secondKey);
  }
  EXPECT_EQ(manager.hostFontOverlayStats().rebuilds, rebuilds)
      << "two full overlays alternate without rebuilding either lent set";
  EXPECT_EQ(manager.hostFontOverlayStats().evictions, 0u);

  // One more overlay exceeds the bound and releases the least recently lent set, which is minted
  // afresh when lent again; the overlay that kept its faces keeps its key.
  manager.setHostFontOverlay(small);
  EXPECT_GT(manager.hostFontOverlayStats().evictions, 0u);
  manager.setHostFontOverlay(second);
  EXPECT_EQ(manager.hostFontKey(), secondKey);
  manager.setHostFontOverlay(first);
  EXPECT_NE(manager.hostFontKey(), firstKey);
}

/// A document face that fails for any reason other than the budget does not release lent faces.
TEST(FontManagerTest, BrokenOwnFaceDoesNotReleaseLentFaces) {
  Registry registry;
  FontManager manager(registry);
  const css::FontFace faces[] = {MakeEmbeddedFace("Lent")};
  manager.setHostFontOverlay(FontManager::HostFontOverlay::Make(faces, nullptr));
  ASSERT_TRUE(static_cast<bool>(manager.findFont("Lent")));
  manager.setHostFontOverlay(nullptr);

  css::FontFace broken;
  broken.familyName = RcString("Broken");
  css::FontFaceSource source;
  source.kind = css::FontFaceSource::Kind::Data;
  source.payload =
      std::make_shared<const std::vector<uint8_t>>(std::vector<uint8_t>{'b', 'a', 'd', '!'});
  broken.sources.push_back(std::move(source));
  manager.addFontFace(broken);
  for (int i = 0; i < 3; ++i) {
    (void)manager.findFont("Broken");
  }
  EXPECT_EQ(manager.hostFontOverlayStats().evictions, 0u);
}

/// The budget a test fills with @p fonts loaded fonts: either a font-count limit with ample bytes,
/// or a byte limit with an ample font count. Every font the tests load is a Public Sans copy.
struct FilledBudget {
  const char* name;  //!< Which limit is the binding one.
  bool byteLimited;  //!< True to bind on bytes, false to bind on the font count.

  /// Builds a manager whose budget holds exactly @p fonts Public Sans faces.
  std::unique_ptr<FontManager> makeManager(Registry& registry, size_t fonts) const {
    const std::vector<uint8_t> data(embedded::kPublicSansMediumOtf.begin(),
                                    embedded::kPublicSansMediumOtf.end());
    return byteLimited ? std::make_unique<FontManager>(registry, RetainedCharge(data) * fonts)
                       : std::make_unique<FontManager>(
                             registry, FontManager::kDefaultMaximumLoadedFontBytes, fonts);
  }
};

constexpr FilledBudget kFilledBudgets[] = {{"font count", false}, {"bytes", true}};

/// Lends one face to @p manager, loads it, and stops lending, leaving it retained but idle.
void LoadAndIdleALentFace(FontManager& manager) {
  const css::FontFace faces[] = {MakeEmbeddedFace("Lent")};
  manager.setHostFontOverlay(FontManager::HostFontOverlay::Make(faces, nullptr));
  ASSERT_THAT(manager.fontData(manager.findFont("Lent")), testing::Not(testing::IsEmpty()));
  manager.setHostFontOverlay(nullptr);
}

/// An earlier external use occurrence must not change standalone rendering: a face that is
/// retained only for a host that no longer lends it gives way to a provider face.
TEST(FontManagerTest, IdleLentFacesYieldTheBudgetToAProviderFace) {
  for (const FilledBudget& budget : kFilledBudgets) {
    SCOPED_TRACE(budget.name);
    Registry registry;
    const auto manager = budget.makeManager(registry, 2);
    FakeFontProvider provider({"ProviderFamily"});
    manager->setFontProvider(&provider);
    const FontHandle fallback = manager->fallbackFont();
    ASSERT_TRUE(static_cast<bool>(fallback));
    LoadAndIdleALentFace(*manager);
    ASSERT_THAT(manager->numLoadedFonts(), Eq(2u));

    const FontHandle provided = manager->findFont("ProviderFamily");
    EXPECT_THAT(provided, testing::Ne(fallback));
    EXPECT_THAT(manager->fontData(provided), testing::Not(testing::IsEmpty()));
    EXPECT_THAT(manager->hostFontOverlayStats().evictions, Eq(1u));
  }
}

/// The packaged fallback face is admitted the same way when idle lent faces fill the budget.
TEST(FontManagerTest, IdleLentFacesYieldTheBudgetToTheFallbackFace) {
  for (const FilledBudget& budget : kFilledBudgets) {
    SCOPED_TRACE(budget.name);
    Registry registry;
    const auto manager = budget.makeManager(registry, 1);
    LoadAndIdleALentFace(*manager);
    ASSERT_THAT(manager->numLoadedFonts(), Eq(1u));

    const FontHandle fallback = manager->fallbackFont();
    EXPECT_THAT(manager->fontData(fallback), testing::Not(testing::IsEmpty()));
    EXPECT_THAT(manager->hostFontOverlayStats().evictions, Eq(1u));
  }
}

/// A malformed WOFF source later in a multi-source @font-face must not clear a retained-budget
/// refusal from an earlier valid source, or idle lent faces would never be released to admit it.
TEST(FontManagerTest, MultiSourceFontFacePreservesRetainedBudgetRefusalAcrossLaterMalformedWoff) {
  for (const FilledBudget& budget : kFilledBudgets) {
    SCOPED_TRACE(budget.name);
    Registry registry;
    const auto manager = budget.makeManager(registry, 2);
    const FontHandle fallback = manager->fallbackFont();
    ASSERT_TRUE(static_cast<bool>(fallback));
    LoadAndIdleALentFace(*manager);
    ASSERT_THAT(manager->numLoadedFonts(), Eq(2u));

    css::FontFace face = MakeEmbeddedFace("OwnWithTrailingBadWoff");
    css::FontFaceSource malformedWoff;
    malformedWoff.kind = css::FontFaceSource::Kind::Data;
    malformedWoff.payload = std::make_shared<const std::vector<uint8_t>>(
        std::vector<uint8_t>{0x77, 0x4F, 0x46, 0x46, 0x00, 0x01, 0x00, 0x00});
    face.sources.push_back(std::move(malformedWoff));
    manager->addFontFace(face);

    const FontHandle loaded = manager->findFont("OwnWithTrailingBadWoff");
    EXPECT_THAT(loaded, testing::Ne(fallback));
    EXPECT_THAT(manager->fontData(loaded), testing::Not(testing::IsEmpty()));
    EXPECT_THAT(manager->hostFontOverlayStats().evictions, Eq(1u));
  }
}

/// Faces a host is lending now are never released to make room, whatever is refused instead.
TEST(FontManagerTest, LentFacesInUseKeepTheirBudget) {
  for (const FilledBudget& budget : kFilledBudgets) {
    SCOPED_TRACE(budget.name);
    Registry registry;
    const auto manager = budget.makeManager(registry, 1);
    FakeFontProvider provider({"ProviderFamily"});
    manager->setFontProvider(&provider);
    const css::FontFace faces[] = {MakeEmbeddedFace("Lent")};
    manager->setHostFontOverlay(FontManager::HostFontOverlay::Make(faces, nullptr));
    const FontHandle lent = manager->findFont("Lent");
    ASSERT_THAT(manager->fontData(lent), testing::Not(testing::IsEmpty()));

    EXPECT_THAT(static_cast<bool>(manager->fallbackFont()), testing::IsFalse());
    EXPECT_THAT(manager->findFont("ProviderFamily"), testing::Ne(lent));
    manager->addFontFace(MakeEmbeddedFace("Own"));
    EXPECT_THAT(manager->findFont("Own"), testing::Ne(lent));
    EXPECT_THAT(manager->findFont("Lent"), Eq(lent));
    EXPECT_THAT(manager->hostFontOverlayStats().evictions, Eq(0u));
  }
}

TEST(FontManagerTest, DefaultFontIsTheEmbeddedFallbackWithoutADefaultFamily) {
  Registry registry;
  FontManager manager(registry);
  manager.addFontFace(MakeEmbeddedFace("Mapped Family"));

  EXPECT_EQ(manager.defaultFont(), manager.fallbackFont());
}

TEST(FontManagerTest, DefaultFontResolvesTheDefaultFamilyThroughGenericNames) {
  Registry registry;
  FontManager manager(registry);
  manager.addFontFace(MakeEmbeddedFace("Mapped Family"));
  manager.setGenericFamilyMapping("serif", "Mapped Family");
  manager.setDefaultFamily("serif");

  const FontHandle font = manager.defaultFont();
  EXPECT_EQ(font, manager.findFont("Mapped Family"));
  EXPECT_NE(font, manager.fallbackFont());
}

TEST(FontManagerTest, DefaultFontFallsBackWhenTheDefaultFamilyIsUnavailable) {
  Registry registry;
  FontManager manager(registry);
  manager.setDefaultFamily("Missing Family");
  EXPECT_EQ(manager.defaultFont(), manager.fallbackFont());

  manager.setDefaultFamily("");
  EXPECT_EQ(manager.defaultFont(), manager.fallbackFont());
}

TEST(FontManagerTest, FamilySelectionChangesRecordTheirRevision) {
  const FakeFontProvider provider({"Provided Family"});
  Registry registry;
  FontManager manager(registry);
  EXPECT_EQ(manager.familySelectionRevision(), 0u);

  manager.setDefaultFamily("serif");
  const uint64_t defaultRevision = manager.fontResourceRevision();
  EXPECT_GT(defaultRevision, 0u);
  EXPECT_EQ(manager.familySelectionRevision(), defaultRevision);

  manager.setDefaultFamily("serif");
  manager.setGenericFamilyMapping("serif", "Mapped Family");
  const uint64_t mappingRevision = manager.fontResourceRevision();
  EXPECT_EQ(mappingRevision, defaultRevision + 1);
  EXPECT_EQ(manager.familySelectionRevision(), mappingRevision);

  manager.setGenericFamilyMapping("SERIF", "Mapped Family");
  EXPECT_EQ(manager.fontResourceRevision(), mappingRevision);
  EXPECT_EQ(manager.familySelectionRevision(), mappingRevision);

  manager.setFontProvider(&provider);
  EXPECT_EQ(manager.familySelectionRevision(), manager.fontResourceRevision());
  EXPECT_GT(manager.familySelectionRevision(), mappingRevision);
}

}  // namespace donner::svg
