#pragma once
/// @file

#include <optional>
#include <ostream>
#include <string_view>

#include "donner/base/EcsRegistry.h"
#include "donner/base/RcString.h"

namespace donner::svg {

/**
 * Represents a resolved reference to an SVG entity.
 *
 * Returned by \ref Reference::resolve.
 */
struct ResolvedReference {
  EntityHandle handle;  //!< Handle to the resolved entity

  /**
   * Implicit conversion operator to Entity
   *
   * @return The entity associated with the handle
   */
  operator Entity() const { return handle.entity(); }

  /// Returns true if this ResolvedReference is non-empty.
  bool valid() const { return bool(handle); }
};

/**
 * Represents a reference to an SVG entity by its href, typically created from a `url(#id)` string.
 *
 * The reference can be resolved to an entity using \ref resolve.
 *
 * Supports both same-document and external references:
 *
 * | **Source** | **`href` value** | **Type** |
 * |------------|------------------|----------|
 * | `url(#id)` | `#id` | Same-document |
 * | `href="#id"` | `#id` | Same-document |
 * | `href="file.svg"` | `file.svg` | External (whole document) |
 * | `href="file.svg#id"` | `file.svg#id` | External (element by ID) |
 *
 * Same-document references are resolved via \ref resolve(). External references require
 * loading the external document first; use \ref isExternal(), \ref documentUrl(), and
 * \ref fragment() to inspect the reference components, then resolve the fragment against
 * the external document's registry.
 *
 * \ref href keeps the authored text, so that it can be written back unchanged. Every member
 * function reads \ref url() instead, which has no surrounding white space.
 */
struct Reference {
  /// Maximum bytes accepted for an SVG href identifier before lookup, hashing, or diagnostics.
  static constexpr size_t kMaximumHrefBytes = 4096;

  RcString href;  //!< The authored href string identifying the referenced entity, e.g. `#id`

  /**
   * Constructs a Reference from an RcString
   * @param href The href string
   */
  /* implicit */ Reference(const RcString& href) : href(href) {}

  /**
   * Constructs a Reference from a C-style string
   * @param href The href string
   */
  /* implicit */ Reference(const char* href) : href(href) {}

  /**
   * Returns the URL of a same-document reference to the element with \p id, for writing it into an
   * attribute or a `url()` value. Percent-encodes the characters that would otherwise be decoded or
   * dropped, so that \ref decodedFragment of the result is \p id. Other characters stay as they
   * are.
   *
   * @param id Element id, valid UTF-8 without NUL.
   */
  static RcString UrlForId(std::string_view id);

  /// Returns \ref href without the white space that the URL parser drops, see
  /// \ref StripUrlWhitespace.
  RcString url() const;

  /**
   * Returns true if this reference points to an external document (i.e., has a document URL
   * component). A reference like `#id` is same-document; `file.svg` or `file.svg#id` is external.
   */
  bool isExternal() const;

  /// Return true when the href is bounded, NUL-free, and valid UTF-8.
  bool hasSafeRepresentation() const;

  /**
   * Returns the document URL component of the reference, or an empty string if this is a
   * same-document reference.
   *
   * Examples:
   * - `#id` → `""`
   * - `file.svg` → `"file.svg"`
   * - `file.svg#elementId` → `"file.svg"`
   * - `path/to/file.svg#id` → `"path/to/file.svg"`
   */
  RcString documentUrl() const;

  /**
   * Returns the fragment component of the reference (without the `#` prefix), or an empty
   * string if there is no fragment. Percent-encoded bytes are not decoded. Also empty for a `data:`
   * URL, whose fragment does not name an element, see \ref dataUrlFragment.
   *
   * Examples:
   * - `#id` → `"id"`
   * - `file.svg` → `""`
   * - `file.svg#elementId` → `"elementId"`
   */
  RcString fragment() const;

  /**
   * Returns a `data:` URL without its fragment, or an empty string for any other reference. The
   * data ends at the first `#`. A `#` that is part of the data is written as `%23`.
   */
  RcString dataUrl() const;

  /**
   * Returns the fragment of a `data:` URL (without the `#` prefix), which selects a view of an
   * embedded SVG file. Percent-encoded bytes are not decoded.
   *
   * @return The fragment, which can be empty, or `std::nullopt` when this is not a `data:` URL or
   *   it has no `#`.
   */
  std::optional<RcString> dataUrlFragment() const;

  /**
   * Returns true for a percent-encoded `data:` URL with a `#`, which the author may have meant as
   * data and not as the start of the fragment. Base64 data has no `#`.
   */
  bool mayHaveUnescapedHash() const;

  /**
   * Returns the \ref fragment component with its percent-encoded bytes decoded, for comparing with
   * an element ID.
   *
   * @return The decoded fragment, or an empty string when there is none or when the reference or
   *   the decoded text is not safe to look up, see \ref hasSafeRepresentation.
   */
  RcString decodedFragment() const;

  /**
   * Returns the id of the element that a same-document reference names, which is its
   * \ref decodedFragment. Two URLs that spell the same id differently have the same result.
   *
   * @return The id, or an empty string when the reference is external or names no id.
   */
  RcString sameDocumentId() const;

  /**
   * Attempts to resolve the reference as a same-document reference using the provided registry.
   * Looks for the element whose id is \ref decodedFragment.
   *
   * Only handles fragment-only references (`#id`). For external references, use \ref isExternal()
   * and load the external document separately.
   *
   * @param registry The Registry to use for resolution
   * @return An optional ResolvedReference, which is empty if resolution fails
   */
  std::optional<ResolvedReference> resolve(Registry& registry) const;

  /**
   * Resolves a fragment identifier against the given registry. Unlike \ref resolve(), this
   * does not require the href to start with `#` - it uses the \ref fragment() component directly.
   * This is used for resolving external references after loading the external document.
   *
   * @param registry The Registry to resolve the fragment against.
   * @return An optional ResolvedReference, which is empty if the fragment is empty or not found.
   */
  std::optional<ResolvedReference> resolveFragment(Registry& registry) const;

  /// Equality operator.
  bool operator==(const Reference& other) const = default;

  /// Outputs the href string to a stream.
  friend std::ostream& operator<<(std::ostream& os, const Reference& ref) { return os << ref.href; }
};

}  // namespace donner::svg
