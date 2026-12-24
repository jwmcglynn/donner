#pragma once
/// @file

#include <cstdint>
#include <memory>
#include <utility>
#include <vector>

#include "donner/svg/components/DocumentResourceFamilyBudget.h"
#include "donner/svg/components/resources/SubDocumentCache.h"

namespace donner::svg::components {

struct SubDocumentAdmissionLease;

/// Internal count admission for retained SVG resource graphs.
/// Resource graphs must be idle/serialized during traversal; the mutex protects metadata only.
class SubDocumentAdmission {
public:
  /// Family-wide admission observations; entity/payload charges are high-water snapshots.
  struct Stats {
    size_t documents = 0;      ///< Retained documents, excluding the original root.
    size_t pending = 0;        ///< Document slots reserved before parser callbacks.
    size_t entities = 0;       ///< Admitted root and descendant entity snapshots.
    size_t payloadBytes = 0;   ///< Admitted parsed-payload snapshots.
    size_t parseAttempts = 0;  ///< Parser calls, including failed calls; never refunded.
    size_t rejections = 0;     ///< Refused admission operations.
  };

  /// Provisional document slots. Destruction refunds slots but not parse attempts.
  class Reservation {
  public:
    ~Reservation();
    Reservation(const Reservation&) = delete;
    Reservation& operator=(const Reservation&) = delete;

  private:
    friend class SubDocumentAdmission;
    explicit Reservation(std::vector<std::shared_ptr<SubDocumentAdmissionState>> states)
        : states_(std::move(states)) {}
    std::vector<std::shared_ptr<SubDocumentAdmissionState>> states_;
    bool active_ = true;
  };

  /// Bind a cache to its owning registry and all requesting admission families.
  /// @param registry Cache owner. @param limits Local ceilings that may tighten the family.
  static std::shared_ptr<SubDocumentAdmission> Bind(Registry& registry,
                                                    const SubDocumentCache::Limits& limits);

  /// Atomically spend one attempt and reserve one pending document slot per requesting family.
  std::unique_ptr<Reservation> beginParse() const;

  /// Admit a returned or cached document's bounded, acyclic retained graph.
  /// @param document Candidate. @param reservation Optional slots reserved before parsing.
  bool admit(const SVGDocumentHandle& document, Reservation* reservation = nullptr) const;

  /**
   * The inputs a re-admission of \p document would read, other than \p document's own nested
   * documents: \p document's entity and payload size, the families of the owning document and of
   * \p document (each by identity and limit revision), and both documents' membership revisions.
   * While the fingerprint is unchanged, re-admitting \p document reaches the same verdict unless
   * one of its nested documents grew or changed families.
   *
   * @param document A document this cache admitted.
   */
  std::vector<uint64_t> fingerprint(const SVGDocumentHandle& document) const;

  /// Inspect the ledger attached to an existing family without creating one.
  /// @param family Family whose admission counters are requested.
  static Stats GetStats(const DocumentResourceFamilyBudget& family);

private:
  struct Snapshot;
  struct Transaction;
  static bool CollectChildren(Snapshot& snapshot, Registry& registry,
                              std::vector<SVGDocumentHandle>& children);
  static bool CollectFilterChildren(Snapshot& snapshot, Registry& registry,
                                    std::vector<SVGDocumentHandle>& children);
  static bool AppendChild(Snapshot& snapshot, const SVGDocumentHandle& child,
                          std::vector<SVGDocumentHandle>& children);
  /**
   * Add \p registry and the documents that it refers to, directly or not, to \p snapshot. The walk
   * holds the access of one document at a time, in addition to what the caller holds.
   *
   * @param snapshot Documents found so far.
   * @param registry Registry to add.
   * @param document Document of \p registry, or null for the cache owner, whose access the caller
   *   holds.
   * @return False if the documents form a cycle or exceed a limit.
   */
  static bool Visit(Snapshot& snapshot, Registry& registry, const SVGDocumentHandle& document);
  static bool Apply(Snapshot& snapshot,
                    const std::vector<std::shared_ptr<SubDocumentAdmissionState>>& states,
                    Reservation* reservation, SubDocumentAdmissionState* initialRoot = nullptr);
  std::vector<std::shared_ptr<SubDocumentAdmissionState>> liveStates() const;

  std::shared_ptr<SubDocumentAdmissionState> primary_;
  std::vector<std::weak_ptr<SubDocumentAdmissionState>> states_;
  std::weak_ptr<SubDocumentAdmissionLease> owner_;
};

}  // namespace donner::svg::components
