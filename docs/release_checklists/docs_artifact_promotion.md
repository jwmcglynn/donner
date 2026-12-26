# Versioned documentation publication and rollback

`MODULE.bazel` supplies Donner's semantic version. `tools/doxygen.sh` exports it to Doxygen,
checks the generated page headers, and records it with the source commit in `docs-version.json`.
Main pushes retain source documentation builds. Once the first versioned site is initialized, a
successful main build automatically composes and publishes a development-docs update.

The public site contains `/0.8.0/` and `/main/`. Release documentation stays bound to its tag;
`main` names a development channel and displays its underlying module version and source commit.
Every page of the latest stable version also has a small page at its old unversioned address, which
redirects there, so existing deep links still work. Its script keeps the query and section; without
scripts the reader arrives at the top of the page and the query is lost. Besides these redirects the
root holds only `docs-site.json` and the version metadata, selector script and styles in `_docs/`;
images, search data and build markers exist only below a version.
Each version has its own search index, assets and reports. The selector preserves a page and
section when they exist in the target version, with an explained index fallback otherwise.

## Automatic development documentation

`build_docs.yaml` retains main-push source builds. The separate `deploy_docs.yaml` listens for
`Build documentation` completion and starts assembly only for a successful push build of this repository's
`main` branch. The source attempt, workflow, repository and commit are independently checked
through GitHub. The read-only assembly job cannot publish or write the archive branch. It retains
one normalized complete tar, a signed composition record and the signature bundle. Packing places
unchanged releases and root redirects first, development content next and changing metadata last; upload
stores those exact tar bytes without recreating the archive.

The separate `github-pages-main` publisher checks that handoff belongs to its exact workflow
run/attempt and commit, verifies both signatures and downloaded tar, then binds the current live
composition and fresh archive-branch tip after acquiring publication serialization. Its signed
assembly base remains provenance; the retained publication plan names the current prior/recovery
site and the exact compare-and-swap target used for writes. The Pages API explicitly names the
same environment as the job.

Automatic publication requires an initialized current site, no bootstrap and exactly the currently
published release roster. It cannot activate a release retained by an unfinished manual promotion.
The incoming main source must descend from the published source; an identical or older source is
skipped. Unknown history, changed releases, changed archive state or ambiguous deployment outcomes
stop mutation. Recovery after an unhealthy cutover uses the verified prior complete site; elective
rollback remains manual.

Before an automatic Pages request, the archive index records its retained candidate as `pending`.
If Pages becomes healthy but the final index update fails, the next serialized publisher restores
and verifies both signed archives, the original successful source build, source ancestry, unchanged
release roster and the exact live candidate before finishing that index update. It retains
`recovery.json` and proceeds against the recovered snapshot; it sends no recovery deployment request.
An accepted index update whose response was lost is recognized only as the exact index-only child
of the expected snapshot. Verified terminal `unchanged` or `restored` outcomes clear pending state.
If a failed or cancelled automatic publisher leaves `pending` recorded while the verified prior
composition remains live, the next serialized publisher clears `pending` only when the retained
`docs-automatic-evidence-<attempt>` artifacts for every completed attempt prove either a positive
`pre-post` stage recorded after the pending snapshot commit but before request intent, or a terminal
failed Pages status on a bound non-SHA `deployment_id`. The publisher durably records request intent
immediately before the Pages POST. Missing legacy receipts or stage records, an intent without a
bound response, a SHA-shaped handle, and missing attempt evidence are unknown outcomes, never proof
that no request was made. Failed Actions environment deployments do not establish Pages status.
An in-flight or succeeded Pages deployment, or a pending candidate that is not verified live, also
stops mutation; the prior site being visible alone does not prove that a delayed Pages request
cannot cut over. Manual promotion and rollback wait for unfinished automatic publication to be
reconciled.

When that evidence cannot prove the outcome, one bounded rule remains. GitHub Pages ends a
deployment that takes longer than ten minutes, and every attempt of the pending run sent its
request, if any, before that attempt completed. The next serialized publisher therefore clears
`pending` once all of the following hold:

1. Every attempt of the pending run has a `failure`, `cancelled` or `timed_out` conclusion. Any
   other conclusion on any attempt, such as `startup_failure`, `skipped` or `stale`, keeps it
   blocked.
2. This publisher run started at least 24 hours (144 times the Pages limit) after the last of
   those attempts completed, both times as GitHub reports them.
3. Pages reports no active deployment for the pending run's build version: an empty status, a
   terminal failed status, or `succeed` only when the verified prior was published under that
   same version.
4. Every other deployment handle that any attempt retained is one Pages reports as terminally
   failed. An active, successful, unknown or unreadable status for such a handle keeps it blocked.
   Every attempt's retained receipt and result are read directly, whether or not its other
   evidence is complete, and each attempt's evidence must be known in full: either its artifact
   was listed, downloaded against its digest and extracted completely, or GitHub's complete
   artifact listing shows no unexpired evidence artifact for that attempt. A listing, download,
   archive or file that cannot be read keeps it blocked, permanently if it never becomes readable;
   a controlled recovery by the maintainer is then the remedy.
5. The complete verified prior composition is the exact live site and the index is unchanged.

Pages answers an empty status both for a build version it no longer tracks and for one it has
never seen, so the status is corroboration, not proof. Safety rests on the documented limit with
that margin and on the full live check against the verified prior. The publisher sends no Pages
request and writes only the index. `recovery.json` then records
`proof: pages-request-window-closed` with the reason the evidence was insufficient, the time the
window closed and the Pages status. While the window is open, `recovery.json` stays
`recovery-required` and names that time as `request_window_closes`. If a request did cut over
after such a clearing, the live site would be that older complete signed composition, with the
release roster as of that request, and the next publisher would stop on the live mismatch.

API refusals report the method, endpoint without query parameters, HTTP status and bounded error
details. Credential values are redacted and control characters escaped. A timeout is reported as
an unknown outcome rather than a confirmed refusal; inspect retained publication evidence before
repeating a write.

The publisher listens only to the separate source-build workflow. Its own manual or automatic
completion does not trigger another publication run. GitHub rejects workflows that listen to
themselves; the workflow policy test rejects that invalid configuration before publication.

## After a repository rename

A rename moves the site to a new address, and GitHub does not say whether a deployed site moves
along. Publication normally requires that the current site is live. When the current composition
was made for a former address, publication also proceeds if both `docs-site.json` and `index.html`
answer 404 at the new address. Rollback has no such exception.

- `the site was composed for another address; compose it again and publish that composition` means
  that the composition was made before the rename. Its selector, styles and version links name the
  old address, so neither publication nor rollback accepts it. Dispatch `selection: compose` again.
- Let the first publication be an automatic one, from a merge to `main`, not a manual one. If the
  new site is not healthy in time, the result is `recovery-required`. The next automatic run can
  finish an automatic publication once its site is healthy. After a manual one that went live, every
  later publication is refused, because the previous composition is not live (#3711). While the new
  address still answers 404, later publications can proceed.
- If Pages answers with a deployment number instead of the commit, automatic recovery can put the
  previous composition at the new address. Its version links are dead, so publish again soon. This
  is kept on purpose: with the previous composition live, the next publication is not blocked for
  this reason, see #3711.
- GitHub's cache can repeat a 404 for about ten minutes. If the first publication went live but its
  index activation failed, wait at least ten minutes before the next attempt; otherwise that attempt
  can mistake the published site for an empty address.

## One-time setup

Configure the existing `github-pages` environment with its sole repository-owner reviewer and exactly
one deployment branch policy for `main` (not tags). Administrator bypass may be enabled or
disabled; the writer requires an explicit setting and uses the normal deployment path. Configure
`github-pages-main` separately with no required reviewers or wait timer and exactly one selected
`main` branch rule. Neither environment needs a new secret. The writer
reads these protections before every data-branch update and Pages POST, including rollback and
recovery, and blocks until setup is complete. Manual release changes, initial migration and elective rollback
use dispatches on `main`; their publication request approves the named candidate and
recovery to the verified prior composition if the candidate cuts over and fails health checks.
Do not approve a request whose candidate or prior identity has changed.

Create an active repository ruleset matching `docs-snapshots` that prevents deletion and
non-fast-forward updates. The storage writer checks these effective rules before creating or
updating that branch. The branch is a data-only store, not a Pages source or executable checkout.
It contains compressed original release archives, complete-site archives, manifests and
attestation verification evidence. New archives use independently compressed 16 MiB raw-tar chunks
with compressed/raw hashes and a final complete-archive digest. Identical chunks are reused; old
whole-stream archive descriptors remain readable. Each stored blob is bounded to 40 MiB. Storage survives Actions expiry.
Every reused release archive is checked against its independently signed release-candidate
record and canonical tag. A self-consistent forged archive/index cannot replace those signed
source bytes. The signed prior composition also prevents removal or replacement of an existing
release. Existing immutable objects cannot be replaced by this writer. Current and prior healthy compositions are kept;
cleanup is a separately reviewed maintenance operation.

Inventory every Pages writer and keep repository Pages settings in Actions/workflow mode. The manual `deploy` and automatic `auto-deploy` jobs in `deploy_docs.yaml` publish complete
sites, serialized by the shared `pages-publish` group. Active transactions are never cancelled;
GitHub may replace an older pending publication with a newer pending request. The old `record`
and single-site `rollback` dispatch forms are retired: a release candidate record selects a
source for composition, never a standalone deployment that could erase other versions.

## Bootstrap a pre-versioned site

A site without `docs-site.json` has no modern composition identity. If its original retained
artifact has expired, the initializer uses a separately approved recovery destination. It does
not claim a landing-page fingerprint is a backup of that historical site.

Standalone composition is read-only and can be prepared even when the archive branch already
exists. It does not read or replace that branch. A standalone artifact cannot be seeded over an
existing archive branch or published without the matching live storage and recovery guards; an
existing store needs a separately reviewed, explicitly approved append-only correction.

First assemble a complete recovery composition with `snapshot_commit: "none"`, `bootstrap: null`,
and the same signed stable-release source for both routes: select that release's docs build as
`main_run` and its signed release-candidate record. The resulting selector explicitly labels
`main` as a recovery snapshot from that release, rather than current development documentation.
Review the whole recovery site and retain its assembly run/attempt, composition record digest
and inner Pages archive digest. Independently record the current public `index.html` SHA-256 and
confirm that `docs-site.json` is absent. This fingerprint is only an observed-site guard.

The one-time environment approval must explicitly accept that a failed initial cutover can
recover to this complete release-based site, which differs from the old prerelease site.
Dispatch `selection: seed` with:

```json
{
  "composition_run": "RECOVERY_ASSEMBLY_RUN_ID/ATTEMPT",
  "composition_sha256": "RECOVERY_COMPOSITION_RECORD_SHA256",
  "bootstrap": {
    "recovery_archive_sha256": "RECOVERY_PAGES_ARCHIVE_SHA256",
    "observed_index_sha256": "OBSERVED_OLD_PUBLIC_INDEX_SHA256",
    "approve_initial_release_recovery": true
  }
}
```

The protected seed accepts only an uninitialized archive branch. It verifies both composition
attestations and the original signed release source, checks the current pre-marker landing page,
and stores the complete recovery site and its proofs durably. It does not publish anything:
`current` and `previous` remain null. Record the returned snapshot commit.

Compose the desired current-main/release site against that exact snapshot tip, copying the same
`bootstrap` object into its request. The signed candidate binds that object and the snapshot tip.
For the first publication, set `prior_composition: "none"` and provide that identical `bootstrap`
object. A boolean alone does not select recovery authority. The publisher independently restores
and re-verifies the recovery composition and release source before cutover, uploads and verifies
its exact archive, and checks the observed old landing page still matches and has no modern marker.

Successful initial publication activates the desired site with `previous: null`; the recovery
site is retained but was never live. If a known unhealthy candidate requires recovery, the job
verifies the distinct full recovery site's marker and assets, then activates its pointer and
reports `recovered-to-bootstrap`. It never reports that as restoration of the old site. Unknown
cutover or activation outcomes remain `recovery-required`. Once either site activates, the
bootstrap exception is rejected; further publication requires a verified exact prior composition.
Do not proceed if proofs, approval, observed identity or the pinned snapshot have changed.

## Compose a candidate

Pick the successful main-push docs build to expose at `/main/`. For a new release, select its
successful `Assemble release candidate` run/attempt and `Release-Candidate-Record` digest.
The composer verifies the record attestation, docs provenance, source artifact digests, tag,
module version and generated header. Existing release versions come from the pinned data branch;
a different archive cannot overwrite an already-retained release version.

A release is taken from `main`. The closed table in `tools/release_branches.py` names the only
exceptions, currently 0.8.1 from `release/v0.8.1`. The docs build, the candidate record and its
attestation of a listed release must all come from that branch, and no other release may. The tag
must name the record's commit and the release must be published, so a later push to the branch
cannot replace the documentation. Publishing the release and its registry entry does not use the
table.

Dispatch `deploy_docs.yaml` on `main`, `selection: compose`, with:

```json
{
  "snapshot_commit": "FULL_SNAPSHOT_BRANCH_SHA",
  "main_run": "RUN_ID/ATTEMPT",
  "release_record_run": "RUN_ID/ATTEMPT",
  "release_record_sha256": "64_LOWERCASE_HEX",
  "bootstrap": null
}
```

Use empty strings for both release-record fields when retaining the existing release set. A
first offline composition can use `snapshot_commit: "none"`, but publication still requires a
verified recovery selection and a fresh composition bound to the seeded branch tip.

The read-only assembly job combines all versions, adds common navigation and inventories, keeps
the redirects from unversioned addresses, verifies the exact archive uploaded to Pages storage, and
attests that archive plus `composition.json`. It retains `github-pages` and
`docs-site-payload-ATTEMPT` for 90 days. The run summary records the composition record SHA-256.
GitHub Pages accepts at most 1 GB, and this tool fewer than 100,000 files and directories. Composition
and packing stop above either limit and list what every version contributes.
The recomposed site is a derived artifact; its manifest records original source hashes and
common chrome hashes. It is not mislabeled as the unmodified release source artifact.

Review the complete candidate and the selector, search, nested links and representative reports.
Retain the assembly run/attempt and composition record digest as the publication selection.

## Publish a complete site

After maintainer publication approval, dispatch `selection: publish` with:

```json
{
  "composition_run": "RUN_ID/ATTEMPT",
  "composition_sha256": "APPROVED_COMPOSITION_RECORD_SHA256",
  "prior_composition": "CURRENT_DURABLE_ARCHIVE_SHA256",
  "bootstrap": null
}
```

The environment-protected job verifies both exact-workflow attestations and source bindings,
restores the durable prior site, and confirms it is still live. It uploads the already verified
candidate and recovery archives in the publication attempt, then verifies both uploads' run,
attempt, name, source commit, ZIP digest and inner archive hash. It persists the candidate and
evidence to the protected branch, downloads and verifies that retained copy, and only then
requests Pages cutover. The signed composition and source identities are unchanged; normal
publication does not rebuild or repack documentation.

Candidate and recovery archives follow the reference upload layout: an explicit `./` root
(directory `.` when read), relative `./` members with parent-directory entries, and GNU
long-name records. This is our reference-aligned transport profile, not a claim about every
format the Pages backend supports. Traversal, links, duplicate members, unreadable entries
and size limits remain rejected. Historical archive restoration is separate and does not
rewrite retained archives.
The publisher checks both exact transport archives before retaining the candidate or requesting
cutover. It also rejects unsafe/duplicate members, unreadable files and exceeded size limits.
Historical archives remain readable for provenance and composition, but a bare-path archive
cannot be selected directly for deployment or recovery. Repacking changes the archive digest:
retain the original evidence and obtain a newly signed, explicitly selected composition rather
than treating the replacement as the previously approved archive.
Compositions from before the root redirects hold a complete second copy of the stable version at the
root. They stay valid as the live prior site, as a recovery archive and as a rollback target.

The Pages build version is the publication execution commit (`GITHUB_SHA`), matching its upload
and OIDC job. The signed assembly retains its separate verified workflow/source identities.
Pages may reuse that SHA as a deployment ID across artifact uploads, so a terminal
SHA-addressed status cannot prove that the latest artifact request has stopped. If publication
fails with such an ID, the job records `recovery-required` and does not automatically request a
rollback. Preserve the candidate, prior archive and receipts; confirm the current request is no
longer in flight using Pages-side evidence before selecting a controlled recovery. Workflow
conclusion, environment-deployment failure and an unchanged prior marker are not that evidence.
Elapsed time alone is not that evidence; the only time-based rule is the automatic request-window
rule under Automatic development documentation, with all of its conditions.
Full live-content checks still gate successful publication. Automatic restoration is
limited to an unambiguous deployment identity; an exact live candidate may instead be adopted
without another Pages request after its retained composition and source proofs are re-verified.

Live verification checks the composition marker, version manifest, root and per-version indexes,
source markers and selector assets. After Pages reports success, promotion, rollback and recovery
allow an eleven-minute propagation window (past GitHub Pages' 600-second CDN cache TTL) with a
shared monotonic deadline, bounded reads and remaining-budget socket timeouts. The 60-minute
deployment jobs leave preparation and recovery allowance around both ten-minute Pages waits and
eleven-minute propagation waits; they do not guarantee arbitrary slow transfers finish. Socket timeouts are cooperative and do not bound platform DNS resolution. Successful activation records the new current/prior pair in
`docs-snapshots`. `docs-promotion-evidence-ATTEMPT` retains the preflight, result and candidate
deployment receipts, including the requested artifact ID and execution commit.

A failure receipt distinguishes `published`, `unchanged`, `restored`, `recovered-to-bootstrap`
and `recovery-required`.
Automatic recovery is limited to the named verified prior artifact, an unchanged snapshot tip,
a known terminal candidate Pages request and the candidate's live marker. Unknown or in-flight
requests, unrelated branch advances and ambiguous live identity stop mutation. A healthy cutover
with an unconfirmed snapshot-index update is `recovery-required`; it does not blindly restore old
content. Inspect the exact receipt and reconcile live and stored identities before continuing.

## Elective rollback after publication

Dispatch `selection: rollback` with:

```json
{
  "target_composition": "PREVIOUS_DURABLE_ARCHIVE_SHA256",
  "snapshot_commit": "FULL_CURRENT_SNAPSHOT_BRANCH_SHA",
  "prior_composition": "CURRENT_DURABLE_ARCHIVE_SHA256"
}
```

Rollback restores the complete selected site from the data branch, verifies its stored
attestation bundles against the original trusted workflow commit, and uploads the exact restored
archive for Pages. It preserves the current site as the recovery artifact, then uses the same
approval, serialization, health and identity guards as publication. It does not need the original
Actions artifacts to remain available. A rollback covers main content, release trees, root
redirects and selector metadata together.
