#include "donner/svg/components/resources/ResourceManagerContext.h"

#include <algorithm>
#include <atomic>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "donner/base/EcsRegistry.h"
#include "donner/base/ParseDiagnostic.h"
#include "donner/base/ParseWarningSink.h"
#include "donner/base/Utils.h"
#include "donner/base/encoding/Decompress.h"
#include "donner/base/encoding/UrlDecode.h"
#include "donner/css/FontFace.h"
#include "donner/svg/components/AttachedIdLookup.h"
#include "donner/svg/components/CurrentView.h"
#include "donner/svg/components/ElementTypeComponent.h"
#include "donner/svg/components/ParsedPayloadResourceBudget.h"
#include "donner/svg/components/SVGDocumentContext.h"
#include "donner/svg/components/StylesheetComponent.h"
#include "donner/svg/components/resources/ImageComponent.h"
#include "donner/svg/components/resources/StylesheetImportLoader.h"
#include "donner/svg/components/resources/SubDocumentCache.h"
#include "donner/svg/graph/Reference.h"
#include "donner/svg/resources/ImageLoader.h"
#include "donner/svg/resources/NullResourceLoader.h"
#include "donner/svg/resources/UrlLoader.h"

namespace donner::svg::components {
namespace {

void AssertNoDocumentWriteAccessForUserCallback(Registry& registry, const char* callbackName) {
  const auto* context = registry.ctx().find<SVGDocumentContext>();
  if (context == nullptr) {
    return;
  }

  UTILS_RELEASE_ASSERT_MSG(!context->currentThreadHasWriteAccess(), callbackName);
}

class WriteAccessGuardedResourceLoader : public ResourceLoaderInterface {
public:
  WriteAccessGuardedResourceLoader(Registry& registry, ResourceLoaderInterface& loader)
      : registry_(registry), loader_(loader) {}

  std::variant<std::vector<uint8_t>, ResourceLoaderError> fetchExternalResource(
      std::string_view url) override {
    AssertNoDocumentWriteAccessForUserCallback(
        registry_, "ResourceLoader must not run while document write access is held");
    return loader_.fetchExternalResource(url);
  }

private:
  Registry& registry_;
  ResourceLoaderInterface& loader_;
};

using CachedFetchResult = std::variant<std::vector<uint8_t>, ResourceLoaderError>;
using ExternalFetchCache = VectorMap<std::string, CachedFetchResult>;

bool ExceedsResourceBudget(const CachedFetchResult& result, size_t maximumResourceSize,
                           size_t remainingResourceBytes) {
  const auto* bytes = std::get_if<std::vector<uint8_t>>(&result);
  return bytes != nullptr &&
         (bytes->size() > maximumResourceSize || bytes->size() > remainingResourceBytes);
}

class BudgetedCachingResourceLoader : public ResourceLoaderInterface {
public:
  BudgetedCachingResourceLoader(ResourceLoaderInterface& loader, ExternalFetchCache& cache,
                                ResourceManagerContext::FetchSecurityStats& securityStats,
                                size_t& remainingAttempts, size_t maximumResourceSize,
                                size_t& remainingResourceBytes,
                                const VectorMap<std::string, size_t>* prechargedBytes = nullptr)
      : loader_(loader),
        cache_(cache),
        securityStats_(securityStats),
        remainingAttempts_(remainingAttempts),
        maximumResourceSize_(maximumResourceSize),
        remainingResourceBytes_(remainingResourceBytes),
        prechargedBytes_(prechargedBytes) {}

  std::variant<std::vector<uint8_t>, ResourceLoaderError> fetchExternalResource(
      std::string_view url) override {
    if (const auto* it = cache_.find(url); it != cache_.end()) {
      ++securityStats_.cacheHits;
      const bool precharged =
          prechargedBytes_ != nullptr && prechargedBytes_->find(url) != prechargedBytes_->end();
      const size_t allowedRemaining =
          precharged ? std::numeric_limits<size_t>::max() : remainingResourceBytes_;
      if (ExceedsResourceBudget(it->second, maximumResourceSize_, allowedRemaining)) {
        // Inspect the resident vector before returning the variant by value. Otherwise a resource
        // that fit earlier in the document can be copied on every cache hit after the remaining
        // aggregate budget has fallen below its size, even though UrlLoader rejects each copy.
        securityStats_.rejected = true;
        return ResourceLoaderError::TooLarge;
      }
      return it->second;
    }

    if (remainingAttempts_ == 0 || remainingResourceBytes_ == 0) {
      remainingResourceBytes_ = 0;
      securityStats_.rejected = true;
      return ResourceLoaderError::TooLarge;
    }

    --remainingAttempts_;
    ++securityStats_.attempts;
    CachedFetchResult result = loader_.fetchExternalResource(url);
    if (ExceedsResourceBudget(result, maximumResourceSize_, remainingResourceBytes_)) {
      // Validate before transferring ownership into the persistent cache. UrlLoader performs the
      // authoritative byte charge after this callback returns, but rejected positive results must
      // not remain resident merely because they never consume that downstream budget.
      securityStats_.rejected = true;
      result = ResourceLoaderError::TooLarge;
    } else if (const auto* bytes = std::get_if<std::vector<uint8_t>>(&result)) {
      securityStats_.cachedBytes += bytes->size();
    }
    cache_.tryEmplace(std::string(url), result);
    return result;
  }

private:
  ResourceLoaderInterface& loader_;
  ExternalFetchCache& cache_;
  ResourceManagerContext::FetchSecurityStats& securityStats_;
  size_t& remainingAttempts_;
  size_t maximumResourceSize_;
  size_t& remainingResourceBytes_;
  const VectorMap<std::string, size_t>* prechargedBytes_;
};

size_t PeekPrechargedCredit(const VectorMap<std::string, size_t>* prechargedBytes,
                            std::string_view url) {
  if (prechargedBytes == nullptr) {
    return 0;
  }
  const auto* it = prechargedBytes->find(url);
  return it != prechargedBytes->end() ? it->second : 0;
}

void ErasePrechargedCredit(VectorMap<std::string, size_t>* prechargedBytes, std::string_view url) {
  if (prechargedBytes != nullptr) {
    prechargedBytes->erase(url);
  }
}

SubDocumentCache::ParseCallback GuardSvgParseCallback(
    Registry& registry, const SubDocumentCache::ParseCallback& callback,
    size_t& remainingResourceBytes) {
  return [&registry, &callback, &remainingResourceBytes](
             const std::vector<uint8_t>& svgContent,
             ParseWarningSink& warningSink) -> std::optional<SVGDocumentHandle> {
    const auto* resources = registry.ctx().find<ResourceManagerContext>();
    if (resources == nullptr || !resources->svgParseCallbackIsBuiltIn()) {
      AssertNoDocumentWriteAccessForUserCallback(
          registry, "SVG parse callback must not run while document write access is held");
    }

    if (svgContent.size() >= 2 && svgContent[0] == 0x1f && svgContent[1] == 0x8b) {
      const size_t expandedLimit =
          std::min(Decompress::kDefaultMaximumOutputSize, remainingResourceBytes);
      const std::string_view compressedSvg(
          reinterpret_cast<const char*>(svgContent.data()),  // NOLINT, allow reinterpret_cast.
          svgContent.size());
      auto maybeExpandedSvg = Decompress::Gzip(compressedSvg, expandedLimit);
      if (maybeExpandedSvg.hasError()) {
        remainingResourceBytes = 0;
        warningSink.add(std::move(maybeExpandedSvg).error());
        return std::nullopt;
      }

      std::vector<uint8_t> expandedSvg = std::move(maybeExpandedSvg).result();
      remainingResourceBytes -= expandedSvg.size();

      // The production SVG parser also recognizes gzip input. Reject another gzip layer here so
      // the callback cannot expand bytes that were never charged to this document's aggregate
      // resource budget.
      if (expandedSvg.size() >= 2 && expandedSvg[0] == 0x1f && expandedSvg[1] == 0x8b) {
        warningSink.add(ParseDiagnostic::Error("Nested gzip-compressed SVG is not supported",
                                               FileOffset::Offset(0)));
        return std::nullopt;
      }

      return callback(expandedSvg, warningSink);
    }

    return callback(svgContent, warningSink);
  };
}

/// Whether \p uri, already without surrounding white space, is loaded through the resource loader.
bool NeedsExternalLoader(std::string_view uri) {
  return !uri.empty() && !uri.starts_with("data:") && !uri.starts_with("#");
}

bool IsBlockedImageReference(const ImageComponent* image, bool allowExternalResources) {
  return image != nullptr && !allowExternalResources &&
         NeedsExternalLoader(StripUrlWhitespace(image->href));
}

bool HasExternalImagesToLoad(Registry& registry) {
  for (auto view = registry.view<ImageComponent>(); auto entity : view) {
    if (registry.all_of<LoadedImageComponent>(entity) ||
        registry.all_of<LoadedSVGImageComponent>(entity)) {
      continue;
    }
    if (NeedsExternalLoader(StripUrlWhitespace(view.get<ImageComponent>(entity).href))) {
      return true;
    }
  }
  return false;
}

bool HasExternalFontFacesToLoad(std::span<const css::FontFace> fontFaces,
                                std::span<const size_t> indexes) {
  for (const size_t index : indexes) {
    for (const css::FontFaceSource& source : fontFaces[index].sources) {
      if (source.kind == css::FontFaceSource::Kind::Url &&
          NeedsExternalLoader(StripUrlWhitespace(std::get<RcString>(source.payload)))) {
        return true;
      }
    }
  }
  return false;
}

void RememberImageFailure(VectorSet<RcString>& failedUrls, const RcString& href) {
  if (failedUrls.size() >= ResourceManagerContext::kMaximumResourceFetchAttempts) {
    return;
  }
  failedUrls.insert(href);
}

SubDocumentCache& PrepareSubDocumentCache(Registry& registry) {
  if (!registry.ctx().contains<SubDocumentCache>()) {
    registry.ctx().emplace<SubDocumentCache>();
  }
  auto& cache = registry.ctx().get<SubDocumentCache>();
  cache.bindFamily(registry);
  cache.setRootEntityCount(registry.storage<Entity>().size());
  if (const auto* payload = registry.ctx().find<ParsedPayloadResourceBudget>()) {
    cache.setRootPayloadBytes(payload->securityStats().retainedBytes);
  }
  return cache;
}

/// The document and view that an `<image>` or `<feImage>` `href` names.
struct ImageTarget {
  RcString url;     //!< URL to fetch, without a fragment. Also the cache key of the plain document.
  RcString viewId;  //!< ID in the fragment, percent-decoded, or empty.
  bool mayHaveUnescapedHash;  //!< See \ref Reference::mayHaveUnescapedHash.

  /// Split \p reference into the URL to fetch and the view to display.
  explicit ImageTarget(const Reference& reference)
      : url(reference.documentUrl()),
        viewId(reference.decodedFragment()),
        mayHaveUnescapedHash(reference.mayHaveUnescapedHash()) {
    if (url.empty()) {
      url = reference.href;
      // A long data URL is accepted, so only its fragment is limited to the length of an href.
      if (const std::optional<RcString> fragment = reference.dataUrlFragment()) {
        url = reference.dataUrl();
        if (fragment->size() <= Reference::kMaximumHrefBytes) {
          viewId = DecodeFragmentId(*fragment);
        }
      }
    }
  }

  /// Cache key of the document that displays the view, or \ref url without one. The URL has
  /// no '#', so the key of a view differs from that of every plain document.
  RcString viewKey() const { return viewId.empty() ? url : RcString(url + "#" + viewId); }
};

/// True if \p viewId names a `view` element in \p document. False for an empty ID.
bool HasView(const SVGDocumentHandle& document, const RcString& viewId) {
  const DocumentReadAccess access(*document);
  return FindViewById(document->registry(), viewId) != entt::null;
}

bool AttachCachedSubDocument(Registry& registry, Entity entity, const ImageTarget& target) {
  auto* cache = registry.ctx().find<SubDocumentCache>();
  if (!cache || !cache->contains(target.url)) {
    return false;
  }
  if (!cache->bindFamily(registry)) {
    return false;
  }
  auto cachedDocument = cache->get(target.url);
  if (cachedDocument && HasView(*cachedDocument, target.viewId)) {
    cachedDocument = cache->get(target.viewKey());
  }
  if (!cachedDocument) {
    return false;
  }
  registry.emplace<LoadedSVGImageComponent>(entity, std::move(*cachedDocument));
  return true;
}

/// Whether \p target names a view that the sub-document limits already refuse. This is known
/// without fetching, so views past a limit do not each charge the resource budget for the file's
/// bytes.
bool IsRefusedView(const Registry& registry, const ImageTarget& target) {
  const auto* cache = registry.ctx().find<SubDocumentCache>();
  if (!cache || target.viewId.empty() || !cache->securityStats().rejected) {
    return false;
  }
  const auto document = cache->get(target.url);
  return document && HasView(*document, target.viewId) && !cache->get(target.viewKey());
}

/**
 * Parse the document that \p target names. Each view gets its own document, because a document
 * displays one view at a time and changing it would lay the document out again for every draw. The
 * cache's limits count each of these like any other sub-document.
 */
std::optional<SVGDocumentHandle> ParseImageDocument(
    SubDocumentCache& cache, const ImageTarget& target, const std::vector<uint8_t>& content,
    const SubDocumentCache::ParseCallback& parseCallback, ParseWarningSink& warningSink) {
  auto document = cache.getOrParse(target.url, content, parseCallback, warningSink);
  if (!document || !HasView(*document, target.viewId)) {
    return document;
  }
  // The plain document already reported the file's warnings.
  ParseWarningSink repeatedWarnings = ParseWarningSink::Disabled();
  auto viewDocument = cache.getOrParse(target.viewKey(), content, parseCallback, repeatedWarnings);
  if (viewDocument) {
    const DocumentWriteAccess access = (*viewDocument)->write();
    (*viewDocument)->registry().ctx().get<SVGDocumentContext>().currentViewId = target.viewId;
  }
  return viewDocument;
}

/// Key that records a failure to load \p target: only the view if the file itself is loaded.
RcString FailureKey(const Registry& registry, const ImageTarget& target) {
  const auto* cache = registry.ctx().find<SubDocumentCache>();
  return cache != nullptr && cache->get(target.url) ? target.viewKey() : target.url;
}

/// Explain a failure to read the data of \p target that an unescaped '#' in it may have caused.
void WarnAboutUnescapedHash(const ImageTarget& target, ParseWarningSink& warningSink) {
  if (target.mayHaveUnescapedHash) {
    warningSink.add([] {
      return ParseDiagnostic::Warning(
          "The data of a data: URL ends at the first '#'. A '#' that is part of the data must be "
          "written as '%23'",
          FileOffset::Offset(0));
    });
  }
}

void LoadSvgImage(Registry& registry, Entity entity, const ImageTarget& target,
                  SvgImageContent& svgContent,
                  const SubDocumentCache::ParseCallback& svgParseCallback,
                  size_t& remainingResourceBytes, VectorSet<RcString>& failedUrls,
                  ParseWarningSink& warningSink) {
  if (!svgParseCallback) {
    warningSink.add(ParseDiagnostic::Error("SVG image references require an SVG parse callback",
                                           FileOffset::Offset(0)));
    RememberImageFailure(failedUrls, target.url);
    registry.emplace<LoadedImageComponent>(entity);
    return;
  }

  auto& cache = PrepareSubDocumentCache(registry);
  auto guardedParseCallback =
      GuardSvgParseCallback(registry, svgParseCallback, remainingResourceBytes);
  auto subDocument =
      ParseImageDocument(cache, target, svgContent.data, guardedParseCallback, warningSink);
  if (subDocument) {
    registry.emplace<LoadedSVGImageComponent>(entity, std::move(*subDocument));
    return;
  }
  if (!cache.get(target.url)) {
    WarnAboutUnescapedHash(target, warningSink);
  }
  RememberImageFailure(failedUrls, FailureKey(registry, target));
  registry.emplace<LoadedImageComponent>(entity);
}

struct BudgetedImageLoadResult {
  ImageLoader::Result result;
  std::optional<size_t> deferredBytes;
  std::shared_ptr<DecodedImageReservation> animationReservation;
  std::shared_ptr<DocumentResourceFamilyBudget> familyBudget;
};

ImageLoader::DecodedImageAdmission MakeAnimationAdmission(
    const Registry& registry, const std::shared_ptr<DocumentResourceFamilyBudget>& familyBudget,
    std::shared_ptr<DecodedImageReservation>& animationReservation) {
  const auto* resources = registry.ctx().find<ResourceManagerContext>();
  const bool allowAnimation =
      resources == nullptr || resources->processingMode() != ProcessingMode::SecureStatic;
  if (!allowAnimation) {
    return [](size_t) { return false; };
  }
  if (!familyBudget) {
    return {};
  }
  return [&animationReservation, familyBudget](size_t bytes) {
    animationReservation = DecodedImageReservation::TryCreate(familyBudget, bytes);
    return animationReservation != nullptr;
  };
}

void FinalizeImageReservations(const ImageLoader::Result& result,
                               std::shared_ptr<DecodedImageReservation>& reservation,
                               std::shared_ptr<DecodedImageReservation>& animationReservation) {
  const auto* pixels = std::get_if<ImageResource>(&result);
  if (pixels == nullptr) {
    reservation.reset();
    animationReservation.reset();
    return;
  }
  if (reservation) {
    reservation->shrinkTo(pixels->data.size());
  }
  if (!pixels->animation) {
    animationReservation.reset();
  }
}

BudgetedImageLoadResult LoadBudgetedImage(Registry& registry, ResourceLoaderInterface& loader,
                                          std::string_view href, size_t& remainingResourceBytes,
                                          std::shared_ptr<DecodedImageReservation>& reservation) {
  size_t maximumDecodedBytes = ImageLoader::kDefaultMaximumDecodedImageSize;
  ImageLoader::DecodedImageAdmission admission;
  std::shared_ptr<DecodedImageReservation> animationReservation;
  std::shared_ptr<DocumentResourceFamilyBudget> familyBudget;
  size_t requiredBytes = 0;

  if (const auto* context = registry.ctx().find<DocumentResourceFamilyContext>();
      context != nullptr && context->budget) {
    familyBudget = context->budget;
    maximumDecodedBytes = std::min(maximumDecodedBytes, familyBudget->limits().decodedImageBytes);
    admission = [&registry, &reservation, &requiredBytes, family = familyBudget](size_t bytes) {
      requiredBytes = bytes;
      if (const auto* reclaimer = registry.ctx().find<DecodedImageCacheReclaimer>();
          reclaimer && reclaimer->callback) {
        reclaimer->callback(registry, bytes);
      }
      if (!family->canReserve(DocumentResourceFamilyBudget::Kind::DecodedImage, bytes)) {
        return false;
      }
      reservation = DecodedImageReservation::Create(family, bytes);
      return reservation != nullptr;
    };
  }

  ImageLoader::DecodedImageAdmission animationAdmission =
      MakeAnimationAdmission(registry, familyBudget, animationReservation);
  ImageLoader imageLoader(loader, UrlLoader::kDefaultMaximumResourceSize, &remainingResourceBytes,
                          maximumDecodedBytes, std::move(admission), std::move(animationAdmission));
  auto result = imageLoader.fromUri(href);
  FinalizeImageReservations(result, reservation, animationReservation);
  return {std::move(result),
          imageLoader.decodedImageAdmissionRefused() ? std::optional(requiredBytes) : std::nullopt,
          std::move(animationReservation), std::move(familyBudget)};
}

bool DeferredImageStillBlocked(Registry& registry, Entity entity, const RcString& href) {
  auto* deferred = registry.try_get<DeferredDecodedImageComponent>(entity);
  if (!deferred) {
    return false;
  }
  if (deferred->href != href) {
    registry.remove<DeferredDecodedImageComponent>(entity);
    return false;
  }
  if (const auto* reclaimer = registry.ctx().find<DecodedImageCacheReclaimer>();
      reclaimer && reclaimer->callback) {
    reclaimer->callback(registry, deferred->requiredBytes);
  }
  const auto* familyContext = registry.ctx().find<DocumentResourceFamilyContext>();
  if (familyContext && familyContext->budget &&
      !familyContext->budget->canReserve(DocumentResourceFamilyBudget::Kind::DecodedImage,
                                         deferred->requiredBytes)) {
    return true;
  }
  registry.remove<DeferredDecodedImageComponent>(entity);
  return false;
}

bool PrepareDeferredImageRetry(Registry& registry, Entity entity, const RcString& href) {
  const auto* loaded = registry.try_get<LoadedImageComponent>(entity);
  if (!loaded) {
    return true;
  }
  if (loaded->image || !registry.all_of<DeferredDecodedImageComponent>(entity) ||
      DeferredImageStillBlocked(registry, entity, href)) {
    return false;
  }
  registry.remove<LoadedImageComponent>(entity);
  return true;
}

void HandleImageLoadError(Registry& registry, Entity entity, const ImageComponent& image,
                          const ImageTarget& target, UrlLoaderError error,
                          const std::optional<size_t>& deferredBytes,
                          VectorSet<RcString>& failedUrls, ParseWarningSink& warningSink) {
  warningSink.add(
      ParseDiagnostic::Error(RcString(std::string(ToString(error))), FileOffset::Offset(0)));
  if (deferredBytes) {
    registry.emplace_or_replace<DeferredDecodedImageComponent>(
        entity, DeferredDecodedImageComponent{image.href, *deferredBytes});
    registry.emplace<LoadedImageComponent>(entity);
    return;
  }
  if (error != UrlLoaderError::ResourceTooLarge) {
    WarnAboutUnescapedHash(target, warningSink);
  }
  RememberImageFailure(failedUrls, FailureKey(registry, target));
  registry.emplace<LoadedImageComponent>(entity);
}

/// True if the file of \p target, or that view of it, is known not to load.
bool HasFailed(const Registry& registry, const ImageTarget& target,
               const VectorSet<RcString>& failedUrls) {
  return failedUrls.contains(target.url) || failedUrls.contains(target.viewKey()) ||
         IsRefusedView(registry, target);
}

void ApplyPrechargedBudgetOutcome(size_t& remainingResourceBytes, size_t remainingBytesCandidate,
                                  size_t prechargedCredit, const UrlLoaderError* error) {
  if (error == nullptr || prechargedCredit == 0) {
    remainingResourceBytes = remainingBytesCandidate;
    return;
  }
  remainingResourceBytes = std::min(remainingResourceBytes, remainingBytesCandidate);
}

void FinalizePrechargedBudget(VectorMap<std::string, size_t>* prechargedBytes, std::string_view url,
                              size_t& remainingResourceBytes, size_t remainingBytesCandidate,
                              size_t prechargedCredit, const UrlLoaderError* error) {
  if (prechargedCredit > 0) {
    ErasePrechargedCredit(prechargedBytes, url);
  }
  ApplyPrechargedBudgetOutcome(remainingResourceBytes, remainingBytesCandidate, prechargedCredit,
                               error);
}

bool ShouldLoadImageEntity(Registry& registry, Entity entity, const ImageComponent& image) {
  return PrepareDeferredImageRetry(registry, entity, image.href) && !image.href.empty() &&
         !std::string_view(image.href).starts_with("#");
}

bool ShouldDeferUncachedExternal(const ExternalFetchCache* fetchedOnlyCache, std::string_view url) {
  return fetchedOnlyCache != nullptr && NeedsExternalLoader(url) &&
         fetchedOnlyCache->find(url) == fetchedOnlyCache->end();
}

void LoadImageEntity(Registry& registry, Entity entity, ResourceLoaderInterface& loader,
                     const SubDocumentCache::ParseCallback& svgParseCallback,
                     size_t& remainingResourceBytes, VectorSet<RcString>& failedUrls,
                     ResourceManagerContext::FetchSecurityStats& securityStats,
                     ParseWarningSink& warningSink, bool loadSvgSubDocuments = true,
                     VectorMap<std::string, size_t>* prechargedBytes = nullptr,
                     const ExternalFetchCache* fetchedOnlyCache = nullptr) {
  if (registry.all_of<LoadedSVGImageComponent>(entity)) {
    return;
  }
  const ImageComponent image{StripUrlWhitespace(registry.get<ImageComponent>(entity).href)};
  if (!ShouldLoadImageEntity(registry, entity, image)) {
    return;
  }
  const ImageTarget target{Reference(image.href)};
  if (ShouldDeferUncachedExternal(fetchedOnlyCache, target.url)) {
    return;
  }
  // Documents that are already loaded stay usable when another view of the file fails.
  if (DeferredImageStillBlocked(registry, entity, image.href) ||
      AttachCachedSubDocument(registry, entity, target)) {
    return;
  }
  if (HasFailed(registry, target, failedUrls)) {
    ++securityStats.cacheHits;
    registry.emplace<LoadedImageComponent>(entity);
    return;
  }

  std::shared_ptr<DecodedImageReservation> reservation;
  const size_t prechargedCredit = PeekPrechargedCredit(prechargedBytes, target.url);
  size_t remainingBytesCandidate = remainingResourceBytes + prechargedCredit;
  auto loadedResult =
      LoadBudgetedImage(registry, loader, target.url, remainingBytesCandidate, reservation);
  auto& imageResult = loadedResult.result;
  if (const auto* error = std::get_if<UrlLoaderError>(&imageResult)) {
    FinalizePrechargedBudget(prechargedBytes, target.url, remainingResourceBytes,
                             remainingBytesCandidate, prechargedCredit, error);
    HandleImageLoadError(registry, entity, image, target, *error, loadedResult.deferredBytes,
                         failedUrls, warningSink);
    return;
  }
  if (auto* svgContent = std::get_if<SvgImageContent>(&imageResult)) {
    if (!loadSvgSubDocuments) {
      return;
    }
    FinalizePrechargedBudget(prechargedBytes, target.url, remainingResourceBytes,
                             remainingBytesCandidate, prechargedCredit, nullptr);
    LoadSvgImage(registry, entity, target, *svgContent, svgParseCallback, remainingResourceBytes,
                 failedUrls, warningSink);
    return;
  }
  FinalizePrechargedBudget(prechargedBytes, target.url, remainingResourceBytes,
                           remainingBytesCandidate, prechargedCredit, nullptr);
  registry.remove<DeferredDecodedImageComponent>(entity);
  registry.emplace<LoadedImageComponent>(
      entity, std::get<ImageResource>(std::move(imageResult)), std::move(reservation),
      std::move(loadedResult.animationReservation), std::move(loadedResult.familyBudget));
}

void LoadImages(Registry& registry, ResourceLoaderInterface& loader,
                const SubDocumentCache::ParseCallback& svgParseCallback,
                size_t& remainingResourceBytes, VectorSet<RcString>& failedUrls,
                ResourceManagerContext::FetchSecurityStats& securityStats,
                bool allowExternalResources, ParseWarningSink& warningSink,
                bool loadSvgSubDocuments = true,
                VectorMap<std::string, size_t>* prechargedBytes = nullptr,
                const ExternalFetchCache* fetchedOnlyCache = nullptr) {
  for (auto view = registry.view<ImageComponent>(); auto entity : view) {
    // Secure-mode external references must not consult either the loader or a warmed cache.
    if (IsBlockedImageReference(&view.get<ImageComponent>(entity), allowExternalResources)) {
      continue;
    }
    LoadImageEntity(registry, entity, loader, svgParseCallback, remainingResourceBytes, failedUrls,
                    securityStats, warningSink, loadSvgSubDocuments, prechargedBytes,
                    fetchedOnlyCache);
  }
}

/**
 * The next entry of the `src` list of \p face that can be tried. This is the only place that
 * decides whether to try an entry. It does not look at the `format()` and `tech()` hints yet.
 *
 * @param face Font face to search.
 * @param first Index of the first entry to look at.
 * @param loaderAvailable Whether external entries can be loaded.
 * @return Index of the entry, or the number of entries if there is none.
 */
std::size_t NextFontSource(const css::FontFace& face, std::size_t first, bool loaderAvailable) {
  const auto canTry = [loaderAvailable](const css::FontFaceSource& source) {
    switch (source.kind) {
      case css::FontFaceSource::Kind::Local: return false;
      case css::FontFaceSource::Kind::Url:
        return loaderAvailable ||
               !NeedsExternalLoader(StripUrlWhitespace(std::get<RcString>(source.payload)));
      case css::FontFaceSource::Kind::Data: return true;
    }
    UTILS_UNREACHABLE();
  };
  const auto begin = face.sources.begin();
  return static_cast<std::size_t>(
      std::find_if(begin + static_cast<std::ptrdiff_t>(first), face.sources.end(), canTry) - begin);
}

/// Whether an entry from \p first on still has to be loaded if the entries before it are no fonts.
bool HasFontSourceToLoad(const css::FontFace& face, std::size_t first, bool loaderAvailable) {
  for (std::size_t i = NextFontSource(face, first, loaderAvailable); i < face.sources.size();
       i = NextFontSource(face, i + 1, loaderAvailable)) {
    if (face.sources[i].kind == css::FontFaceSource::Kind::Url) {
      return true;
    }
  }
  return false;
}

/// Replace the URL of \p source by the bytes that it names. Returns false if that fails.
bool LoadFontSource(css::FontFaceSource& source, const RcString& url,
                    ResourceLoaderInterface& loader, size_t& remainingResourceBytes,
                    UrlLoader& urlLoader, VectorMap<std::string, size_t>* prechargedBytes,
                    ParseWarningSink& warningSink) {
  const size_t prechargedCredit = PeekPrechargedCredit(prechargedBytes, url);
  std::variant<UrlLoader::Result, UrlLoaderError> maybeFontData;
  if (prechargedCredit > 0) {
    size_t remainingBytesForUrl = remainingResourceBytes + prechargedCredit;
    UrlLoader singleUrlLoader(loader, UrlLoader::kDefaultMaximumResourceSize,
                              &remainingBytesForUrl);
    maybeFontData = singleUrlLoader.fromUri(url);
    ErasePrechargedCredit(prechargedBytes, url);
    if (const auto* error = std::get_if<UrlLoaderError>(&maybeFontData)) {
      remainingResourceBytes = *error == UrlLoaderError::ResourceTooLarge
                                   ? 0
                                   : std::min(remainingResourceBytes, remainingBytesForUrl);
    } else {
      remainingResourceBytes = remainingBytesForUrl;
    }
  } else {
    maybeFontData = urlLoader.fromUri(url);
  }
  if (const auto* error = std::get_if<UrlLoaderError>(&maybeFontData)) {
    warningSink.add(ParseDiagnostic::Error(
        RcString(std::string("Could not load font ") + url + ": " + std::string(ToString(*error))),
        FileOffset::Offset(0)));
    return false;
  }
  UrlLoader::Result fontData = std::get<UrlLoader::Result>(std::move(maybeFontData));
  source.kind = css::FontFaceSource::Kind::Data;
  source.payload = std::make_shared<const std::vector<uint8_t>>(std::move(fontData.data));
  return true;
}

/**
 * Load the `src` entries of \p face in order, up to the first one that is a font.
 *
 * An entry is checked only if a later one could still be loaded. An entry that is no font is then
 * removed, and so are the entries after the first font, so loading the same face again does not
 * check them again.
 *
 * @param face Font face to load.
 * @param loader Loader for the entries.
 * @param remainingResourceBytes Shared aggregate byte budget.
 * @param urlLoader Loader helper for non-precharged entries.
 * @param prechargedBytes Precharged byte credits for prefetched external entries.
 * @param loaderAvailable Whether external entries can be loaded.
 * @param fetched If not null, only external entries in this cache can be loaded.
 * @param checkFont Decides whether a loaded entry is a font.
 * @param warningSink Sink to collect warnings.
 * @return False if the next entry is external and not in \p fetched.
 */
bool LoadFontFace(css::FontFace& face, ResourceLoaderInterface& loader,
                  size_t& remainingResourceBytes, UrlLoader& urlLoader,
                  VectorMap<std::string, size_t>* prechargedBytes, bool loaderAvailable,
                  const ExternalFetchCache* fetched, const FontSourceCheck& checkFont,
                  ParseWarningSink& warningSink) {
  const auto count = std::ranges::count(face.sources, css::FontFaceSource::Kind::Local,
                                        &css::FontFaceSource::kind);
  for (std::ptrdiff_t i = 0; i < count; ++i) {
    warningSink.add(
        ParseDiagnostic::Error("Unsupported font face source kind", FileOffset::Offset(0)));
  }

  std::size_t index = NextFontSource(face, 0, loaderAvailable);
  while (index < face.sources.size()) {
    css::FontFaceSource& source = face.sources[index];
    if (source.kind == css::FontFaceSource::Kind::Url) {
      const RcString url = StripUrlWhitespace(std::get<RcString>(source.payload));
      if (fetched && NeedsExternalLoader(url) && fetched->find(url) == fetched->end()) {
        return false;
      }
      if (!LoadFontSource(source, url, loader, remainingResourceBytes, urlLoader, prechargedBytes,
                          warningSink)) {
        index = NextFontSource(face, index + 1, loaderAvailable);
        continue;
      }
    }
    if (!HasFontSourceToLoad(face, index + 1, loaderAvailable)) {
      return true;
    }

    const auto entry = face.sources.begin() + static_cast<std::ptrdiff_t>(index);
    if (checkFont(source) != FontSourceVerdict::NotAFont) {
      // If the check has no answer, more requests would not help. Text can still try the bytes.
      face.sources.erase(entry + 1, face.sources.end());
      return true;
    }
    warningSink.add(ParseDiagnostic::Warning(
        RcString("A src entry of the font face '" + std::string(std::string_view(face.familyName)) +
                 "' is not a supported font, trying the next one"),
        FileOffset::Offset(0)));
    face.sources.erase(entry);
    index = NextFontSource(face, index, loaderAvailable);
  }
  return true;
}

/// Whether \p stylesheet is an applied author stylesheet that declares imports.
/// Whether \p stylesheet is an applied author stylesheet, which may declare imports.
bool IsAuthorCssStylesheet(const Registry& registry, Entity entity,
                           const StylesheetComponent& stylesheet) {
  return !stylesheet.isUserAgentStylesheet && stylesheet.isActive() &&
         (stylesheet.isDocumentLinkedStylesheet || HasSvgNamespace(registry, entity));
}

/// Why an external stylesheet import may not be fetched at all, or nullptr if it may.
const char* ExternalImportRefusal(ProcessingMode mode, bool hasLoader) {
  if (mode == ProcessingMode::SecureStatic || mode == ProcessingMode::SecureAnimated) {
    return "CSS @import was not loaded: external resources are disabled in secure processing mode";
  }
  if (!hasLoader) {
    return "CSS @import was not loaded: no ResourceLoader provided";
  }
  return nullptr;
}

/// Whether \p url has a positive (already charged) entry in the shared external-fetch cache.
bool HasCachedBytes(const ExternalFetchCache& cache, std::string_view url) {
  const auto* it = cache.find(url);
  return it != cache.end() && std::holds_alternative<std::vector<uint8_t>>(it->second);
}

/// As for images, an external fetch refused for size latches the aggregate budget closed.
void LatchAggregateOnOversizedFetch(UrlLoaderError error, bool external, size_t& remainingBytes) {
  if (error == UrlLoaderError::ResourceTooLarge && external) {
    remainingBytes = 0;
  }
}

/// Charge \p bytes to the aggregate budget, latching it closed if they do not fit.
bool ChargeAggregateBytes(size_t& remainingBytes, size_t bytes) {
  if (bytes > remainingBytes) {
    remainingBytes = 0;
    return false;
  }
  remainingBytes -= bytes;
  return true;
}

/// Map import diagnostics from local CSS offsets to the document source of the `<style>` element.
void MapImportWarnings(ParseWarningSink& warnings, const StylesheetSourceMap& sourceMap) {
  warnings.mapSourceRanges([&](const SourceRange& range) {
    if (const auto point = sourceMap.mapPointToDocumentSource(range.start)) {
      return SourceRange{*point, *point};
    }
    return range;
  });
}

}  // namespace

ResourceManagerContext::ResourceManagerContext(Registry& registry,
                                               size_t maximumAggregateResourceSize,
                                               size_t maximumExternalFetchAttempts)
    : registry_(registry),
      remainingResourceBytes_(maximumAggregateResourceSize),
      maximumResourceFetchAttempts_(maximumExternalFetchAttempts),
      remainingResourceFetchAttempts_(maximumExternalFetchAttempts) {
  registry_.on_destroy<StylesheetComponent>().connect<&ResourceManagerContext::onStylesheetDestroy>(
      this);
}

void ResourceManagerContext::onStylesheetDestroy(Registry&, Entity) {
  layeredFontOrderRevision_.reset();
  importRootsChanged_ = true;
}

uint64_t ResourceManagerContext::NextCacheGeneration() {
  static std::atomic<uint64_t> next{1};
  return next.fetch_add(1, std::memory_order_relaxed);
}

void ResourceManagerContext::setResourceLoader(std::unique_ptr<ResourceLoaderInterface>&& loader) {
  cacheGeneration_ = NextCacheGeneration();
  inFlightReservedFetchAttempts_ = 0;
  layeredFontOrderRevision_.reset();
  failedImageUrls_.clear();
  for (const Entity entity : registry_.view<DeferredDecodedImageComponent>()) {
    registry_.remove<LoadedImageComponent>(entity);
  }
  registry_.clear<DeferredDecodedImageComponent>();
  externalFetchCache_.clear();
  prechargedExternalBytes_.clear();
  admittedExternalSvgs_.clear();
  if (auto* cache = registry_.ctx().find<SubDocumentCache>()) {
    cache->clearFailures();
  }
  loader_ = std::move(loader);
}

void ResourceManagerContext::loadResources(ParseWarningSink& warningSink,
                                           const FontSourceCheck& checkFont) {
  NullResourceLoader nullLoader;
  if (processingMode_ == ProcessingMode::SecureStatic ||
      processingMode_ == ProcessingMode::SecureAnimated) {
    LoadImages(registry_, nullLoader, svgParseCallback_, remainingResourceBytes_, failedImageUrls_,
               fetchSecurityStats_, false, warningSink);
    return;
  }

  WriteAccessGuardedResourceLoader guardedLoader(
      registry_, loader_ ? *loader_ : static_cast<ResourceLoaderInterface&>(nullLoader));
  ResourceLoaderInterface& uncappedLoader =
      loader_ ? static_cast<ResourceLoaderInterface&>(guardedLoader)
              : static_cast<ResourceLoaderInterface&>(nullLoader);
  BudgetedCachingResourceLoader cachedLoader(
      uncappedLoader, externalFetchCache_, fetchSecurityStats_, remainingResourceFetchAttempts_,
      UrlLoader::kDefaultMaximumResourceSize, remainingResourceBytes_, &prechargedExternalBytes_);

  if (!loader_ && (HasExternalImagesToLoad(registry_) ||
                   HasExternalFontFacesToLoad(fontFaces_, fontFaceIndexesToLoad_))) {
    warningSink.add(ParseDiagnostic::Error(
        "Could not load external resources, no ResourceLoader provided", FileOffset::Offset(0)));
  }

  const bool deferUncachedExternal =
      remainingResourceFetchAttempts_ == 0 && inFlightReservedFetchAttempts_ > 0;
  LoadImages(registry_, cachedLoader, svgParseCallback_, remainingResourceBytes_, failedImageUrls_,
             fetchSecurityStats_, true, warningSink, /*loadSvgSubDocuments=*/true,
             &prechargedExternalBytes_, deferUncachedExternal ? &externalFetchCache_ : nullptr);
  loadPendingFontFaces(cachedLoader, deferUncachedExternal, checkFont, warningSink);
}

bool ResourceManagerContext::loadResourcesForFontQuery(ParseWarningSink& warningSink,
                                                       const FontSourceCheck& checkFont) {
  const auto* context = registry_.ctx().find<SVGDocumentContext>();
  if (context == nullptr || !context->currentThreadHasWriteAccess()) {
    loadResources(warningSink, checkFont);
    return true;
  }
  if (processingMode_ == ProcessingMode::SecureStatic ||
      processingMode_ == ProcessingMode::SecureAnimated) {
    return true;
  }

  // This thread holds write access, so use only what the application already provided.
  NullResourceLoader nullLoader;
  BudgetedCachingResourceLoader cachedLoader(
      nullLoader, externalFetchCache_, fetchSecurityStats_, remainingResourceFetchAttempts_,
      UrlLoader::kDefaultMaximumResourceSize, remainingResourceBytes_, &prechargedExternalBytes_);
  return loadPendingFontFaces(cachedLoader, true, checkFont, warningSink);
}

bool ResourceManagerContext::loadPendingFontFaces(ResourceLoaderInterface& loader, bool onlyFetched,
                                                  const FontSourceCheck& checkFont,
                                                  ParseWarningSink& warningSink) {
  UrlLoader urlLoader(loader, UrlLoader::kDefaultMaximumResourceSize, &remainingResourceBytes_);
  const ExternalFetchCache* fetched = onlyFetched ? &externalFetchCache_ : nullptr;
  for (const std::size_t index : fontFaceIndexesToLoad_) {
    if (!LoadFontFace(fontFaces_[index], loader, remainingResourceBytes_, urlLoader,
                      &prechargedExternalBytes_, loader_ != nullptr, fetched, checkFont,
                      warningSink)) {
      return false;
    }
  }

  for (std::size_t index : fontFaceIndexesToLoad_) {
    fontFaceQueued_[index] = false;
  }
  fontFaceIndexesToLoad_.clear();
  return true;
}

namespace {

using PendingUrlRecorder = std::function<void(std::string_view, bool)>;

void RecordPendingUrl(ResourceManagerContext::PendingExternalFetches& pending,
                      VectorMap<std::string, std::size_t>& urlIndexes,
                      const ExternalFetchCache& cache, size_t remainingAttempts,
                      std::string_view rawUrl, bool isStylesheetImport) {
  if (!NeedsExternalLoader(rawUrl) || UrlLoader::validateExternalUriRepresentation(rawUrl) ||
      cache.find(rawUrl) != cache.end()) {
    return;
  }
  if (const auto* existing = urlIndexes.find(rawUrl); existing != urlIndexes.end()) {
    pending.urls[existing->second].isStylesheetImport |= isStylesheetImport;
    return;
  }
  if (pending.urls.size() >= remainingAttempts) {
    return;
  }
  std::string url(rawUrl);
  urlIndexes.tryEmplace(url, pending.urls.size());
  pending.urls.push_back(
      ResourceManagerContext::PendingExternalUrl{std::move(url), isStylesheetImport});
}

std::variant<UrlLoader::Result, RcString> CacheOnlyStylesheetFetch(
    const ExternalFetchCache& cache, const PendingUrlRecorder& recordUrl, std::string_view url) {
  if (!NeedsExternalLoader(url)) {
    NullResourceLoader nullLoader;
    UrlLoader urlLoader(nullLoader, UrlLoader::kDefaultMaximumResourceSize);
    auto result = urlLoader.fromUri(url);
    if (const auto* error = std::get_if<UrlLoaderError>(&result)) {
      return RcString(std::string(ToString(*error)));
    }
    return std::get<UrlLoader::Result>(std::move(result));
  }
  if (UrlLoader::validateExternalUriRepresentation(url)) {
    return RcString("");
  }
  if (const auto* it = cache.find(url); it != cache.end()) {
    // A cached positive entry was already admitted and charged when it entered the cache, so reuse
    // it even if remainingResourceBytes_ has since dropped below its size.
    if (const auto* bytes = std::get_if<std::vector<uint8_t>>(&it->second)) {
      return UrlLoader::Result{*bytes, std::string()};
    }
    return RcString("");
  }
  recordUrl(url, /*isStylesheetImport=*/true);
  return RcString("");
}

void CollectPendingStylesheetImportUrls(Registry& registry, const std::vector<Entity>& importing,
                                        const std::vector<Entity>& importRoots,
                                        bool importRootsChanged, uint64_t cacheGeneration,
                                        const ExternalFetchCache& cache,
                                        const PendingUrlRecorder& recordUrl) {
  auto view = registry.view<StylesheetComponent>();
  const bool importsPending = importRootsChanged || importing != importRoots ||
                              std::any_of(view.begin(), view.end(), [&](Entity entity) {
                                const auto& stylesheet = view.get<StylesheetComponent>(entity);
                                return IsAuthorCssStylesheet(registry, entity, stylesheet) &&
                                       stylesheet.importGeneration != cacheGeneration;
                              });
  if (!importsPending) {
    return;
  }
  StylesheetImportBudget budget;
  const StylesheetImportFetch cacheOnlyFetch = [&](std::string_view url, std::size_t) {
    return CacheOnlyStylesheetFetch(cache, recordUrl, url);
  };
  for (const Entity entity : view) {
    const auto& stylesheet = view.get<StylesheetComponent>(entity);
    if (!IsAuthorCssStylesheet(registry, entity, stylesheet) ||
        stylesheet.stylesheet.imports().empty()) {
      continue;
    }
    ParseWarningSink disabledSink = ParseWarningSink::Disabled();
    (void)LoadStylesheetImports(stylesheet.stylesheet, stylesheet.mediaEnvironment(),
                                cacheOnlyFetch, budget, disabledSink);
  }
}

bool ImageNeedsExternalPrefetch(const Registry& registry, Entity entity) {
  if (registry.all_of<LoadedSVGImageComponent>(entity)) {
    return false;
  }
  const auto* loaded = registry.try_get<LoadedImageComponent>(entity);
  return loaded == nullptr ||
         (!loaded->image && registry.all_of<DeferredDecodedImageComponent>(entity));
}

void CollectPendingImageUrls(const Registry& registry, const VectorSet<RcString>& failedImageUrls,
                             const PendingUrlRecorder& recordUrl) {
  const auto* subDocCache = registry.ctx().find<SubDocumentCache>();
  for (auto view = registry.view<const ImageComponent>(); const Entity entity : view) {
    if (!ImageNeedsExternalPrefetch(registry, entity)) {
      continue;
    }
    const RcString href = StripUrlWhitespace(view.get<const ImageComponent>(entity).href);
    if (!NeedsExternalLoader(href)) {
      continue;
    }
    const ImageTarget target{Reference(href)};
    if (HasFailed(registry, target, failedImageUrls) ||
        (subDocCache != nullptr && subDocCache->contains(target.url))) {
      continue;
    }
    recordUrl(target.url, /*isStylesheetImport=*/false);
  }
}

void CollectPendingExtraUrls(const Registry& registry,
                             std::span<const std::string_view> extraExternalUrls,
                             const PendingUrlRecorder& recordUrl) {
  const auto* subDocCache = registry.ctx().find<SubDocumentCache>();
  for (const std::string_view url : extraExternalUrls) {
    if (!NeedsExternalLoader(url)) {
      continue;
    }
    const RcString key(url);
    if (subDocCache != nullptr && (subDocCache->contains(key) || subDocCache->isRejected(key))) {
      continue;
    }
    recordUrl(url, /*isStylesheetImport=*/false);
  }
}

void CollectPendingFontFaceUrl(const css::FontFace& face, const ExternalFetchCache& cache,
                               const PendingUrlRecorder& recordUrl) {
  for (std::size_t i = NextFontSource(face, 0, /*loaderAvailable=*/true); i < face.sources.size();
       i = NextFontSource(face, i + 1, /*loaderAvailable=*/true)) {
    const css::FontFaceSource& source = face.sources[i];
    if (source.kind != css::FontFaceSource::Kind::Url) {
      continue;
    }
    const RcString url = StripUrlWhitespace(std::get<RcString>(source.payload));
    if (!NeedsExternalLoader(url)) {
      continue;
    }
    if (const auto* cached = cache.find(url); cached != cache.end()) {
      if (std::holds_alternative<ResourceLoaderError>(cached->second)) {
        continue;
      }
      // Stop behind cached positive bytes; loadResourcesForFontQuery will advance past them only
      // if checkFont rejects them.
      return;
    }
    recordUrl(url, /*isStylesheetImport=*/false);
    return;
  }
}

bool FetchOnePendingExternalResource(
    const ResourceManagerContext::PendingExternalFetches& pending,
    const ResourceManagerContext::PendingExternalUrl& entry, size_t& remainingBytes,
    size_t& remainingAttempts, size_t* attemptedCount,
    std::vector<std::pair<std::string, ResourceManagerContext::FetchedExternalResource>>& results) {
  if (remainingAttempts == 0 || remainingBytes == 0) {
    results.emplace_back(entry.url, ResourceLoaderError::TooLarge);
    return false;
  }
  --remainingAttempts;
  if (attemptedCount != nullptr) {
    ++(*attemptedCount);
  }
  auto result = pending.loader->fetchExternalResource(entry.url);
  if (const auto* error = std::get_if<ResourceLoaderError>(&result)) {
    const bool keepGoing = *error != ResourceLoaderError::TooLarge;
    if (!keepGoing) {
      remainingBytes = 0;
    }
    results.emplace_back(entry.url, std::move(result));
    return keepGoing;
  }
  const auto& bytes = std::get<std::vector<uint8_t>>(result);
  if (bytes.size() > pending.maximumResourceSize || bytes.size() > remainingBytes) {
    // Discard oversized payloads immediately so a batch cannot exceed the document byte budget in
    // temporary memory before commit runs.
    remainingBytes = 0;
    results.emplace_back(entry.url, ResourceLoaderError::TooLarge);
    return false;
  }
  remainingBytes -= bytes.size();
  results.emplace_back(entry.url, std::move(result));
  return true;
}

void ChargeCommittedExternalResource(const std::string& url,
                                     ResourceManagerContext::FetchedExternalResource& result,
                                     size_t& remainingResourceBytes,
                                     VectorMap<std::string, size_t>& prechargedExternalBytes,
                                     ResourceManagerContext::FetchSecurityStats& stats) {
  if (const auto* error = std::get_if<ResourceLoaderError>(&result)) {
    if (*error == ResourceLoaderError::TooLarge) {
      stats.rejected = true;
      remainingResourceBytes = 0;
    }
    return;
  }
  if (ExceedsResourceBudget(result, UrlLoader::kDefaultMaximumResourceSize,
                            remainingResourceBytes)) {
    stats.rejected = true;
    remainingResourceBytes = 0;
    result = ResourceLoaderError::TooLarge;
    return;
  }
  const auto& bytes = std::get<std::vector<uint8_t>>(result);
  stats.cachedBytes += bytes.size();
  remainingResourceBytes -= bytes.size();
  if (!bytes.empty()) {
    prechargedExternalBytes.insertOrAssign(url, bytes.size());
  }
}

bool CanAcceptStylesheetImportResult(const UrlLoader::Result& loaded, bool newFetch,
                                     size_t maximumBytes, size_t& remainingResourceBytes,
                                     ResourceManagerContext::FetchSecurityStats& stats) {
  if ((newFetch && !ChargeAggregateBytes(remainingResourceBytes, loaded.data.size())) ||
      loaded.data.size() > maximumBytes) {
    stats.rejected = true;
    return false;
  }
  return true;
}

bool CanPrefetchExternalResources(ProcessingMode mode, bool hasLoader, size_t remainingAttempts,
                                  size_t remainingBytes) {
  return mode != ProcessingMode::SecureStatic && mode != ProcessingMode::SecureAnimated &&
         hasLoader && remainingAttempts > 0 && remainingBytes > 0;
}

}  // namespace

ResourceManagerContext::PendingExternalFetches
ResourceManagerContext::collectPendingExternalFetches(
    bool includeImages, bool includeStylesheetImports, bool includeFonts,
    std::span<const std::string_view> extraExternalUrls) const {
  PendingExternalFetches pending;
  if (!CanPrefetchExternalResources(processingMode_, loader_ != nullptr,
                                    remainingResourceFetchAttempts_, remainingResourceBytes_)) {
    return pending;
  }

  VectorMap<std::string, std::size_t> urlIndexes;
  const PendingUrlRecorder recordUrl = [&](std::string_view rawUrl, bool isStylesheetImport) {
    RecordPendingUrl(pending, urlIndexes, externalFetchCache_, remainingResourceFetchAttempts_,
                     rawUrl, isStylesheetImport);
  };
  if (includeStylesheetImports) {
    CollectPendingStylesheetImportUrls(registry_, importingStylesheets(), importRoots_,
                                       importRootsChanged_, cacheGeneration_, externalFetchCache_,
                                       recordUrl);
  }
  if (includeImages) {
    CollectPendingImageUrls(registry_, failedImageUrls_, recordUrl);
  }
  if (!extraExternalUrls.empty()) {
    CollectPendingExtraUrls(registry_, extraExternalUrls, recordUrl);
  }
  if (includeFonts) {
    for (const std::size_t index : fontFaceIndexesToLoad_) {
      CollectPendingFontFaceUrl(fontFaces_[index], externalFetchCache_, recordUrl);
    }
  }
  if (!pending.urls.empty()) {
    const size_t reservedAttempts = pending.urls.size();
    remainingResourceFetchAttempts_ -= reservedAttempts;
    inFlightReservedFetchAttempts_ += reservedAttempts;
    pending.loader = loader_;
    pending.cacheGeneration = cacheGeneration_;
    pending.maximumResourceSize = UrlLoader::kDefaultMaximumResourceSize;
    pending.remainingBytes = remainingResourceBytes_;
    pending.remainingAttempts = reservedAttempts;
    pending.attemptsReserved = true;
  }
  return pending;
}

std::vector<std::pair<std::string, ResourceManagerContext::FetchedExternalResource>>
ResourceManagerContext::fetchPendingExternalResources(const PendingExternalFetches& pending,
                                                      const std::function<bool()>& shouldCancel,
                                                      size_t* attemptedCount) {
  if (attemptedCount != nullptr) {
    *attemptedCount = 0;
  }
  std::vector<std::pair<std::string, FetchedExternalResource>> results;
  if (!pending.loader || pending.urls.empty()) {
    return results;
  }
  size_t remainingBytes = pending.remainingBytes;
  size_t remainingAttempts = pending.remainingAttempts;
  results.reserve(pending.urls.size());
  for (const PendingExternalUrl& entry : pending.urls) {
    if (shouldCancel && shouldCancel()) {
      return {};
    }
    if (!FetchOnePendingExternalResource(pending, entry, remainingBytes, remainingAttempts,
                                         attemptedCount, results)) {
      break;
    }
  }
  return results;
}

namespace {

bool HasInFlightOnlyAttempts(size_t remainingAttempts, size_t inFlightReservedAttempts) {
  return remainingAttempts == 0 && inFlightReservedAttempts > 0;
}

bool ShouldDeferImageLookup(Registry& registry, Entity entity, const RcString& href,
                            bool allowExternalResources, bool inFlightDeferred) {
  return DeferredImageStillBlocked(registry, entity, href) ||
         (allowExternalResources && inFlightDeferred);
}

}  // namespace

bool ResourceManagerContext::hasDeferredInFlightFetch(std::string_view url) const {
  return HasInFlightOnlyAttempts(remainingResourceFetchAttempts_, inFlightReservedFetchAttempts_) &&
         NeedsExternalLoader(url) && externalFetchCache_.find(url) == externalFetchCache_.end();
}

void ResourceManagerContext::releaseUnusedFetchAttempts(uint64_t cacheGeneration,
                                                        size_t unusedAttempts,
                                                        size_t executedAttempts) {
  if (cacheGeneration_ != cacheGeneration) {
    return;
  }
  const size_t releasableUnused = std::min(unusedAttempts, inFlightReservedFetchAttempts_);
  inFlightReservedFetchAttempts_ -= releasableUnused;
  const size_t headroom = maximumResourceFetchAttempts_ >= remainingResourceFetchAttempts_
                              ? maximumResourceFetchAttempts_ - remainingResourceFetchAttempts_
                              : 0;
  remainingResourceFetchAttempts_ += std::min(releasableUnused, headroom);
  const size_t settledExecuted = std::min(executedAttempts, inFlightReservedFetchAttempts_);
  inFlightReservedFetchAttempts_ -= settledExecuted;
}

namespace {

bool ConsumeCommitBudgetSlot(bool attemptsReserved, size_t& remainingResourceFetchAttempts,
                             size_t& remainingResourceBytes,
                             ResourceManagerContext::FetchSecurityStats& stats) {
  if (remainingResourceBytes == 0 || (!attemptsReserved && remainingResourceFetchAttempts == 0)) {
    remainingResourceBytes = 0;
    stats.rejected = true;
    return false;
  }
  if (!attemptsReserved) {
    --remainingResourceFetchAttempts;
  }
  ++stats.attempts;
  return true;
}

}  // namespace

void ResourceManagerContext::commitFetchedExternalResources(
    uint64_t cacheGeneration, std::span<const PendingExternalUrl> entries,
    std::vector<std::pair<std::string, FetchedExternalResource>> fetched, bool attemptsReserved) {
  if (cacheGeneration_ != cacheGeneration) {
    return;
  }
  for (std::size_t i = 0; i < fetched.size(); ++i) {
    UTILS_RELEASE_ASSERT_MSG(i < entries.size() && entries[i].url == fetched[i].first,
                             "Fetched external resource batch does not match collected metadata");
    auto& [url, result] = fetched[i];
    if (externalFetchCache_.find(url) != externalFetchCache_.end()) {
      continue;
    }
    if (!ConsumeCommitBudgetSlot(attemptsReserved, remainingResourceFetchAttempts_,
                                 remainingResourceBytes_, fetchSecurityStats_)) {
      return;
    }
    ChargeCommittedExternalResource(url, result, remainingResourceBytes_, prechargedExternalBytes_,
                                    fetchSecurityStats_);
    externalFetchCache_.tryEmplace(std::move(url), std::move(result));
  }
}

std::optional<SVGDocumentHandle> ResourceManagerContext::loadExternalSVG(
    std::string_view url, ParseWarningSink& warningSink) {
  if (UrlLoader::validateExternalUriRepresentation(url)) {
    fetchSecurityStats_.rejected = true;
    warningSink.add([] {
      ParseDiagnostic err;
      err.reason = "Rejected external SVG reference with an invalid or oversized URL";
      return err;
    });
    return std::nullopt;
  }
  const RcString boundedUrl(url);
  // In secure modes, external resource loading is disabled.
  if (processingMode_ == ProcessingMode::SecureStatic ||
      processingMode_ == ProcessingMode::SecureAnimated) {
    return std::nullopt;
  }

  if (!loader_) {
    ParseDiagnostic err;
    err.reason = "Could not load external SVG, no ResourceLoader provided";
    warningSink.add(std::move(err));
    return std::nullopt;
  }

  if (!svgParseCallback_) {
    ParseDiagnostic err;
    err.reason = "External SVG references require an SVG parse callback";
    warningSink.add(std::move(err));
    return std::nullopt;
  }

  auto& cache = PrepareSubDocumentCache(registry_);

  // Check if already cached.
  if (auto cached = cache.get(boundedUrl)) {
    return cached;
  }
  if (cache.isRejected(boundedUrl)) {
    return std::nullopt;
  }
  if (hasDeferredInFlightFetch(url)) {
    return std::nullopt;
  }

  // Fetch the file content using the same per-resource and aggregate budgets as images and fonts.
  WriteAccessGuardedResourceLoader guardedLoader(registry_, *loader_);
  BudgetedCachingResourceLoader cachedLoader(
      guardedLoader, externalFetchCache_, fetchSecurityStats_, remainingResourceFetchAttempts_,
      UrlLoader::kDefaultMaximumResourceSize, remainingResourceBytes_, &prechargedExternalBytes_);
  const size_t prechargedCredit = PeekPrechargedCredit(&prechargedExternalBytes_, url);
  size_t remainingBytesForUrl = remainingResourceBytes_ + prechargedCredit;
  UrlLoader urlLoader(cachedLoader, UrlLoader::kDefaultMaximumResourceSize, &remainingBytesForUrl);
  auto fetchResult = urlLoader.fromUri(url);
  FinalizePrechargedBudget(&prechargedExternalBytes_, url, remainingResourceBytes_,
                           remainingBytesForUrl, prechargedCredit,
                           std::get_if<UrlLoaderError>(&fetchResult));
  if (std::holds_alternative<UrlLoaderError>(fetchResult)) {
    ParseDiagnostic err;
    const auto loaderError = std::get<UrlLoaderError>(fetchResult);
    err.reason = std::string("Failed to load external SVG '") + std::string(url) +
                 "': " + std::string(ToString(loaderError));
    warningSink.add(std::move(err));
    cache.rememberFailure(boundedUrl);
    return std::nullopt;
  }
  auto& data = std::get<UrlLoader::Result>(fetchResult).data;
  SubDocumentCache::ParseCallback guardedParseCallback =
      GuardSvgParseCallback(registry_, svgParseCallback_, remainingResourceBytes_);
  return cache.getOrParse(boundedUrl, data, guardedParseCallback, warningSink);
}

std::optional<SVGDocumentHandle> ResourceManagerContext::loadAdmittedExternalSVG(
    std::string_view url, ParseWarningSink& warningSink) {
  const auto fingerprint = [this](const SVGDocumentHandle& document) {
    const auto* cache = registry_.ctx().find<SubDocumentCache>();
    return cache != nullptr ? cache->admissionFingerprint(document) : std::vector<uint64_t>();
  };
  if (const auto* it = admittedExternalSvgs_.find(url);
      it != admittedExternalSvgs_.end() && it->second.cacheGeneration == cacheGeneration_ &&
      it->second.fingerprint == fingerprint(it->second.document)) {
    return it->second.document;
  }
  std::optional<SVGDocumentHandle> document = loadExternalSVG(url, warningSink);
  if (document) {
    admittedExternalSvgs_.insertOrAssign(
        RcString(url), AdmittedExternalSvg{*document, cacheGeneration_, fingerprint(*document)});
  } else {
    // A refused document keeps no earlier verdict: the next request checks admission again.
    admittedExternalSvgs_.erase(url);
  }
  return document;
}

std::vector<Entity> ResourceManagerContext::importingStylesheets() const {
  std::vector<Entity> result;
  for (auto view = registry_.view<StylesheetComponent>(); const Entity entity : view) {
    const auto& stylesheet = view.get<StylesheetComponent>(entity);
    if (IsAuthorCssStylesheet(registry_, entity, stylesheet) &&
        !stylesheet.stylesheet.imports().empty()) {
      result.push_back(entity);
    }
  }
  return result;
}

bool ResourceManagerContext::loadStylesheetImports(ParseWarningSink& warningSink) {
  // Any author stylesheet that was reparsed (gaining or losing imports), removed, or started or
  // stopped applying since the last pass can change how the shared budget divides among the
  // remaining importing sheets.
  auto view = registry_.view<StylesheetComponent>();
  std::vector<Entity> importing = importingStylesheets();
  const bool pending = importRootsChanged_ || importing != importRoots_ ||
                       std::any_of(view.begin(), view.end(), [&](Entity entity) {
                         const auto& stylesheet = view.get<StylesheetComponent>(entity);
                         return IsAuthorCssStylesheet(registry_, entity, stylesheet) &&
                                stylesheet.importGeneration != cacheGeneration_;
                       });
  if (!pending) {
    return false;
  }
  if (HasInFlightOnlyAttempts(remainingResourceFetchAttempts_, inFlightReservedFetchAttempts_)) {
    return false;
  }
  importRootsChanged_ = false;
  importRoots_ = std::move(importing);

  // Reload every importing stylesheet in one pass so the document-wide import budget does not
  // depend on edit history. Repeated URLs are answered by the shared external-fetch cache.
  StylesheetImportBudget budget;
  const StylesheetImportFetch fetch = [this](std::string_view url, size_t maximumBytes) {
    return fetchStylesheetImport(url, maximumBytes);
  };
  bool reloaded = false;
  for (const Entity entity : view) {
    auto& stylesheet = view.get<StylesheetComponent>(entity);
    if (!IsAuthorCssStylesheet(registry_, entity, stylesheet)) {
      continue;
    }
    if (stylesheet.stylesheet.imports().empty()) {
      stylesheet.importGeneration = cacheGeneration_;
      continue;
    }
    reloaded = true;
    ParseWarningSink warnings =
        warningSink.isEnabled() ? ParseWarningSink() : ParseWarningSink::Disabled();
    std::vector<StylesheetImportOrigin> origins;
    std::vector<css::Stylesheet> imported = LoadStylesheetImports(
        stylesheet.stylesheet, stylesheet.mediaEnvironment(), fetch, budget, warnings, &origins);
    MapImportWarnings(warnings, stylesheet.sourceMap);
    warningSink.merge(std::move(warnings));
    stylesheet.setImportedStylesheets(std::move(imported), cacheGeneration_, std::move(origins));
  }
  if (reloaded) {
    layeredFontOrderRevision_.reset();
  }
  return reloaded;
}

std::variant<UrlLoader::Result, RcString> ResourceManagerContext::fetchStylesheetImport(
    std::string_view url, size_t maximumBytes) {
  const bool external = NeedsExternalLoader(url);
  if (external) {
    if (const char* refusal = ExternalImportRefusal(processingMode_, loader_ != nullptr)) {
      return RcString(refusal);
    }
    if (hasDeferredInFlightFetch(url)) {
      return RcString("CSS @import was deferred while another prefetch is in flight");
    }
  }

  NullResourceLoader nullLoader;
  WriteAccessGuardedResourceLoader guardedLoader(
      registry_, loader_ ? *loader_ : static_cast<ResourceLoaderInterface&>(nullLoader));
  // The shared cache applies only the fixed per-resource cap, so its outcome for a URL never
  // depends on this pass's remaining import allowance; that allowance is enforced afterwards.
  // A stylesheet already admitted to the cache was charged by the fetch that admitted it, so its
  // reuse is not refused when the remaining aggregate budget is now smaller (or latched closed).
  size_t cacheHitAllowance = std::numeric_limits<size_t>::max();
  BudgetedCachingResourceLoader cachedLoader(
      guardedLoader, externalFetchCache_, fetchSecurityStats_, remainingResourceFetchAttempts_,
      UrlLoader::kDefaultMaximumResourceSize,
      HasCachedBytes(externalFetchCache_, url) ? cacheHitAllowance : remainingResourceBytes_,
      &prechargedExternalBytes_);
  // Data URLs decode without any loader; only external URLs reach the application's loader.
  ResourceLoaderInterface& loader = external ? static_cast<ResourceLoaderInterface&>(cachedLoader)
                                             : static_cast<ResourceLoaderInterface&>(nullLoader);
  const size_t attemptsBefore = fetchSecurityStats_.attempts;
  UrlLoader urlLoader(loader, UrlLoader::kDefaultMaximumResourceSize);
  auto result = urlLoader.fromUri(url);
  if (const auto* error = std::get_if<UrlLoaderError>(&result)) {
    LatchAggregateOnOversizedFetch(*error, external, remainingResourceBytes_);
    return RcString("CSS @import was not loaded: " + std::string(ToString(*error)));
  }

  // A new fetch is now resident in the shared cache, so charge the document's aggregate budget
  // before any pass-specific check, even if this pass then refuses the bytes. Cache hits were
  // charged by the fetch that admitted them, and data URLs are part of the document text.
  auto& loaded = std::get<UrlLoader::Result>(result);
  const bool newFetch = fetchSecurityStats_.attempts != attemptsBefore;
  if (external && !newFetch) {
    ErasePrechargedCredit(&prechargedExternalBytes_, url);
  }
  // The pass allowance is also enforced by the import loader; checking it here keeps an oversized
  // result from being handed back at all.
  if (!CanAcceptStylesheetImportResult(loaded, newFetch, maximumBytes, remainingResourceBytes_,
                                       fetchSecurityStats_)) {
    return RcString("CSS @import was not loaded: " +
                    std::string(ToString(UrlLoaderError::ResourceTooLarge)));
  }
  return std::move(loaded);
}

void ResourceManagerContext::queueFontFace(std::size_t index) {
  if (index >= fontFaceQueued_.size()) {
    fontFaceQueued_.resize(index + 1, false);
  }
  if (!fontFaceQueued_[index]) {
    fontFaceQueued_[index] = true;
    fontFaceIndexesToLoad_.push_back(index);
  }
}

void ResourceManagerContext::addFontFaces(std::span<const css::FontFace> fontFaces) {
  for (const css::FontFace& fontFace : fontFaces) {
    std::string identity = css::FontFaceIdentityKey(fontFace);
    if (const auto* it = fontFaceIndexByIdentity_.find(identity);
        it != fontFaceIndexByIdentity_.end()) {
      // Already registered. Re-queue the stored copy so a source that has not resolved yet gets
      // another attempt; one that already resolved is skipped by the load pass.
      queueFontFace(it->second);
      if (std::ranges::find(programmaticFontFaces_, it->second) == programmaticFontFaces_.end()) {
        programmaticFontFaces_.push_back(it->second);
        layeredFontOrderRevision_.reset();
      }
      continue;
    }

    fontFaceIndexByIdentity_.tryEmplace(std::move(identity), fontFaces_.size());
    queueFontFace(fontFaces_.size());
    programmaticFontFaces_.push_back(fontFaces_.size());
    layeredFontOrderRevision_.reset();
    fontFaces_.push_back(fontFace);
  }
}

std::optional<std::size_t> ResourceManagerContext::registerStylesheetFontFace(
    const css::FontFace& face) {
  std::string identity = css::FontFaceIdentityKey(face);
  if (const auto* found = fontFaceIndexByIdentity_.find(identity);
      found != fontFaceIndexByIdentity_.end()) {
    queueFontFace(found->second);
    return found->second;
  }
  if (stylesheetFontFaceCount_ >= kMaximumStylesheetFontFaces) {
    stylesheetFontFaceLimitRejected_ = true;
    return std::nullopt;
  }
  const std::size_t index = fontFaces_.size();
  fontFaceIndexByIdentity_.tryEmplace(std::move(identity), index);
  queueFontFace(index);
  fontFaces_.push_back(face);
  ++stylesheetFontFaceCount_;
  return index;
}

bool ResourceManagerContext::removeUnusedStylesheetFontFaces(std::span<const std::size_t> used) {
  std::vector<bool> keep(fontFaces_.size());
  for (const std::size_t index : used) {
    keep[index] = true;
  }
  for (const std::size_t index : programmaticFontFaces_) {
    keep[index] = true;
  }
  const auto removed = static_cast<std::size_t>(std::ranges::count(keep, false));
  if (removed == 0) {
    return false;
  }

  std::vector<std::size_t> newIndex(fontFaces_.size());
  std::vector<css::FontFace> kept;
  for (std::size_t index = 0; index < fontFaces_.size(); ++index) {
    if (keep[index]) {
      newIndex[index] = kept.size();
      kept.push_back(std::move(fontFaces_[index]));
    }
  }
  fontFaces_ = std::move(kept);
  stylesheetFontFaceCount_ -= removed;
  stylesheetFontFaceLimitRejected_ = false;

  VectorMap<std::string, size_t> indexByIdentity;
  for (auto& [identity, index] : fontFaceIndexByIdentity_) {
    if (keep[index]) {
      indexByIdentity.tryEmplace(std::move(identity), newIndex[index]);
    }
  }
  fontFaceIndexByIdentity_ = std::move(indexByIdentity);
  for (std::size_t& index : programmaticFontFaces_) {
    index = newIndex[index];
  }
  const std::vector<size_t> queued = std::exchange(fontFaceIndexesToLoad_, {});
  fontFaceQueued_.clear();
  for (const std::size_t index : queued) {
    if (keep[index]) {
      queueFontFace(newIndex[index]);
    }
  }
  layeredFontFaceOrder_.reset();
  layeredFontOrderRevision_.reset();
  return true;
}

void ResourceManagerContext::setLayeredStylesheetFontOrder(
    std::vector<std::size_t> authorOrder, std::optional<std::uint64_t> documentRevision) {
  std::vector<bool> authored(fontFaces_.size());
  for (const std::size_t index : authorOrder) {
    authored[index] = true;
  }
  std::vector<std::size_t> order;
  order.reserve(programmaticFontFaces_.size() + authorOrder.size());
  for (std::size_t index : programmaticFontFaces_) {
    if (!authored[index]) {
      order.push_back(index);
    }
  }
  order.insert(order.end(), authorOrder.begin(), authorOrder.end());
  layeredFontFaceOrder_ = std::move(order);
  layeredFontOrderRevision_ = documentRevision;
}

std::optional<Vector2i> ResourceManagerContext::getImageSize(Entity entity) const {
  if (const auto* loadedImageComponent = registry_.try_get<LoadedImageComponent>(entity);
      loadedImageComponent && loadedImageComponent->image) {
    return Vector2i(loadedImageComponent->image->width, loadedImageComponent->image->height);
  }

  return std::nullopt;
}

void ResourceManagerContext::loadInlineImageResources() {
  NullResourceLoader nullLoader;
  ParseWarningSink disabledSink = ParseWarningSink::Disabled();
  LoadImages(registry_, nullLoader, svgParseCallback_, remainingResourceBytes_, failedImageUrls_,
             fetchSecurityStats_, /*allowExternalResources=*/false, disabledSink,
             /*loadSvgSubDocuments=*/false);
}

const LoadedImageComponent* ResourceManagerContext::getLoadedImageComponent(Entity entity) const {
  const auto* authored = registry_.try_get<ImageComponent>(entity);
  const bool allowExternalResources = processingMode_ == ProcessingMode::DynamicInteractive;
  if (IsBlockedImageReference(authored, allowExternalResources)) {
    return nullptr;
  }
  if (!authored) {
    return nullptr;
  }
  const ImageComponent stripped{StripUrlWhitespace(authored->href)};
  const ImageComponent* image = &stripped;
  if (!PrepareDeferredImageRetry(registry_, entity, image->href)) {
    return registry_.try_get<LoadedImageComponent>(entity);
  }
  const ImageTarget target{Reference(image->href)};
  if (failedImageUrls_.contains(target.url)) {
    ++fetchSecurityStats_.cacheHits;
    return nullptr;
  }
  if (ShouldDeferImageLookup(registry_, entity, image->href, allowExternalResources,
                             hasDeferredInFlightFetch(target.url))) {
    return nullptr;
  }

  NullResourceLoader nullLoader;
  WriteAccessGuardedResourceLoader guardedLoader(
      registry_, loader_ ? *loader_ : static_cast<ResourceLoaderInterface&>(nullLoader));
  ResourceLoaderInterface& uncappedLoader =
      loader_ ? static_cast<ResourceLoaderInterface&>(guardedLoader)
              : static_cast<ResourceLoaderInterface&>(nullLoader);
  BudgetedCachingResourceLoader cachedLoader(
      uncappedLoader, externalFetchCache_, fetchSecurityStats_, remainingResourceFetchAttempts_,
      UrlLoader::kDefaultMaximumResourceSize, remainingResourceBytes_);
  ResourceLoaderInterface& imageLoader = allowExternalResources
                                             ? static_cast<ResourceLoaderInterface&>(cachedLoader)
                                             : static_cast<ResourceLoaderInterface&>(nullLoader);
  std::shared_ptr<DecodedImageReservation> reservation;
  auto loadedResult =
      LoadBudgetedImage(registry_, imageLoader, target.url, remainingResourceBytes_, reservation);
  auto& imageResult = loadedResult.result;
  if (std::holds_alternative<ImageResource>(imageResult)) {
    registry_.remove<DeferredDecodedImageComponent>(entity);
    return &registry_.emplace<LoadedImageComponent>(
        entity, std::get<ImageResource>(std::move(imageResult)), std::move(reservation),
        std::move(loadedResult.animationReservation), std::move(loadedResult.familyBudget));
  }

  if (loadedResult.deferredBytes) {
    registry_.emplace_or_replace<DeferredDecodedImageComponent>(
        entity, DeferredDecodedImageComponent{image->href, *loadedResult.deferredBytes});
    return nullptr;
  }

  RememberImageFailure(failedImageUrls_, target.url);

  // TODO(jwm): Plumb loading error out, and handle SvgImageContent once sub-document
  // rendering is implemented.
  return nullptr;
}

}  // namespace donner::svg::components
