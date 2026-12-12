# Design: Editor Paint Server Editing

**Status:** In Progress. The feature lands in reviewed stages under
[#3112](https://github.com/jwmcglynn/donner/issues/3112), and the implementation plan checklist
records which stages are on `main`. The headless gradient users
query and the copy-before-write editing operations are implemented in
`//donner/editor:paint_server_editing` with tests for every sharing rule. The toolbar fill and
stroke popup edits paint type and gradient stops through them, and the editor-control server
exposes the same edits. On-canvas gradient handles are not built yet.
**Author:** Not attributed
**Model:** Withheld
**Created:** 2026-12-09

## Summary

Editing a gradient in an SVG editor is dangerous because gradients are shared by reference. One
`<linearGradient>` can paint many shapes through `fill`, `stroke`, inline style, stylesheet rules,
another gradient's `href` template, or an animation value. A naive edit to the gradient changes
every one of those shapes, including shapes the user never selected and shapes that are hidden.

This design adds a headless editor module that answers two questions and performs one class of
edit:

1. **Who uses this gradient?** A bounded, cycle-safe query that finds every (element, property)
   reference to a gradient, rendered or not.
2. **What does the selection paint with?** A classification of the selected elements' fill or
   stroke as none, solid, linear, radial, mixed, or read-only with a reason.
3. **Edit without side effects.** Paint operations (paint type, stops, geometry, spread, transform
   remapping) that fork a shared gradient into a self-contained copy before writing, so an edit
   never changes an object outside the selection. Each operation is exactly one undo step.

The module is UI-free so the inspector panel, on-canvas handles, and automation can share it.

## Goals

- **The sharing rule:** an edit to the paint of the selected elements never changes how any other
  element renders, and never changes any other property of the selected elements.
- Find every reference to a gradient: presentation attributes, inline `style`, author stylesheet
  rules, `href` template chains (transitively), and animation `values`, `from`, `to`, and `by`,
  counting elements inside `<defs>`, `<symbol>`, `<marker>`, hidden layers, and `display: none`
  subtrees.
- Stay bounded on hostile documents: reference cycles and over-budget fan-out produce an explicit
  "users unknown" result, and the edit becomes read-only rather than guessing.
- Edit in place when every user of a gradient is in the edit target, so documents do not
  accumulate needless copies.
- Remove a gradient when an edit drops its last user, in the same undo step, and never remove a
  gradient that had no users before the edit.
- Keep imported `objectBoundingBox` gradients intact: stop edits work, and geometry edits are
  expressed in the gradient's own units.

## Non-Goals

- On-canvas gradient handles, a shared-by-N indicator, and selecting every user of a gradient.
- Separate solid color editing; solid paint writes go through the existing fill and stroke path.
- Pattern paint servers. A `<pattern>` paint classifies as read-only (unsupported).
- Editing gradients referenced from other documents. External references are read-only.
- Cross-document gradient libraries or swatches.

## Next Steps

- Add on-canvas handles for linear endpoints and radial center, radius, and focal point that call
  the geometry operations.

## Implementation Plan

- [x] Milestone 1: Users query and classification
  - [x] Engine query for parsed animation value lists (`svg::AnimatedAttributeValues`).
  - [x] Engine queries for author rules outside the style queries
        (`svg::HasAuthorStyleRulesOutsideQueries`) and a gradient's own rendered transform
        (`SVGGradientElement::authoredGradientTransform`).
  - [x] `PaintServerUsageIndex`: one bounded document walk indexing declarations, `href`
        templates, and animation values.
  - [x] `ClassifyTargetPaint` over computed style with read-only reasons.
- [x] Milestone 2: Copy-before-write operations
  - [x] Expose `EditorApp::setStylePropertiesOnElement` so a single element can be repointed
        through the existing inline style path.
  - [x] Paint type, stop add/move/remove, stop color and opacity, reverse, linear endpoints,
        radial geometry, gradient transform, spread method, and element remapping.
  - [x] Unused gradient cleanup in the same undo step.
- [ ] Milestone 3: Editor surfaces
  - [x] Fill and stroke popup driven by `ClassifySelectionPaint`: paint type row, Donner-rendered
        ramp with stop editing, read-only states, paint keys, one undo step per gesture.
  - [x] Editor-control `paint_command` for paint type and stop edits.
  - [ ] On-canvas gradient handles.

## Proposed Architecture

### Users query

`PaintServerUsageIndex` walks the document once, in tree order, under the same traversal budget the
editor uses for focus views. For every element it records:

- `fill` and `stroke` declarations from the presentation attribute, the inline `style`, and every
  matched author stylesheet rule, parsed with the property registry. Every declaration counts, not
  only the cascade winner: a losing declaration still names the gradient in the source and would
  render if the winner were removed. Custom property substitutions (`var()`) fall back to the
  computed paint.
- The gradient's `href` template reference.
- Animation value lists that target `fill` or `stroke`.

`usersOf(gradient)` returns direct users plus, transitively, users of every gradient that inherits
from it through `href`. Revisiting a gradient during that closure is a cycle and makes the result
incomplete. When the walk exceeds its budget, the whole index is incomplete and every query
reports "users unknown". Matching an element against the stylesheet is charged one unit per rule,
and is skipped entirely when no rule declares `fill` or `stroke`.

Some references belong to no single element: a stylesheet declaration names a gradient whether or
not its selector matches anything now (it may match later, for example under `:hover`), and an
animation can retarget a gradient's `href`, and a custom property value such as
`--paint: url(#g)` reaches every `var()` paint that substitutes it. The index reports gradients
named that way as **pinned**.

The index also records the id named by every same-document reference that resolves to nothing,
from any of the sources above (for example `fill="url(#missing) green"`, a stylesheet rule, an
`href` to a deleted template, an animation value, or a custom property), and the missing target of
an animation element's `href`. A new element given such an id would start receiving the reference,
so new gradients never take one.

The style queries the index uses see only author rules with document source. When any author
stylesheet has `@import` rules, or rules without source (such as a stylesheet built through the
DOM), the cascade may apply rules the index cannot read, so the whole index is incomplete: users
are unknown, nothing is deleted, and `!important` declarations cannot be ruled out. A `<style>`
edit applied through the editor's incremental source path keeps its rules' source ranges, so it
does not by itself make the index incomplete.

### Edit target and classification

The edit target is the selected elements crossed with one paint property. `ClassifyTargetPaint`
reads each element's computed paint and returns the common kind, `Mixed` when kinds differ, or
`ReadOnly` with one of these reasons:

| Reason | When |
| --- | --- |
| Important style rule | A matched `!important` rule declares the property. |
| Use definition | The element is a `<use>` instance whose definition subtree declares the property. |
| External reference | The paint or any template in its `href` chain is in another document. |
| Users unknown | The users query hit a cycle or its budget, or the document has stylesheet rules it cannot read. |
| Unsupported paint | The paint references something other than a gradient. |

A reference to a missing element classifies as its fallback color, or none. When the index is
incomplete, gradients, and references to elements the index cannot find, are read-only with
"users unknown"; solid and none paints still classify as such (see Known limitations).

### The sharing rule

An operation groups target elements by the gradient they show. For each gradient:

- If every user of the gradient is in the edit target, the gradient has no `href` template, and it
  is not pinned, the operation edits it in place.
- Otherwise the operation forks it: it flattens the template chain into a self-contained gradient
  (its own stops, geometry, units, spread, and transform, with no `href`), inserts it into the root
  `<defs>` (created if missing) under a collision-checked readable id such as `shape-fill`, and
  repoints only the target elements to it through inline style. Copied stops carry their computed
  color (including its alpha) and opacity, so the copy renders the same even when the original's
  stops were styled by rules keyed on the original, `currentColor`, inheritance, or a translucent
  color. The values go in presentation attributes, or in inline style when any stylesheet rule
  declares a stop property, since such a rule may also match the copy's stops. The original gradient
  is untouched. A copy cannot reproduce animations on the gradient or its stops, so an edit that
  would copy an animated gradient is refused as read-only.

Flattening follows the engine's template rules, so the copy renders what the original rendered:

- Stops come from the first gradient in the chain with any child other than `<title>`, `<desc>`,
  or `<metadata>`, even when that child is not a `<stop>` (the copy then has no stops).
- `gradientUnits` and `spreadMethod` come from the first gradient that sets them, even to an invalid
  value, which selects the default and stops inheritance.
- Geometry lengths come from the first gradient of the same kind whose value parses; an invalid
  length is ignored and inherited past.
- The transform comes from the first gradient that authors one through `gradientTransform` or a
  CSS `transform`, as the renderer applies it, including the `transform-origin` pivot. When CSS may
  style the transform (a stylesheet rule declares `transform` or `transform-origin`, or the chain
  does in inline style or a `transform-origin` attribute), the copy carries it as an inline
  `transform` with a zero `transform-origin` instead of `gradientTransform`, so rules keyed on the
  original cannot be lost and normal rules matching the copy cannot override it.

`href` and animation users are never in the edit target, so a gradient that is a template or an
animation value always forks. A stylesheet rule user is never rewritten; the target element gets an
inline style that overrides the rule. A forked gradient whose last user moved away is deleted in the
same undo step, as is any template that only it used. Nothing is deleted when the index is
incomplete, and a pinned gradient is never deleted.

An edit whose result equals the current value (the same color, spread, transform, offset, or
geometry) neither copies nor writes the gradient, so documents do not accumulate needless copies.
An element that a `<use>` instance references is edited like any other element, and its instances
show the edit, as they show every other change to that element.

| Situation | Result |
| --- | --- |
| Sole user | Edits in place. |
| One of two users selected | Forks; the other user keeps the original. |
| All users selected | Edits in place. |
| User through an `href` chain | Forks into a flat copy. |
| User through a `<style>` rule | Rule left alone; target gets inline style. |
| `!important` rule | Read-only. |
| User in a hidden layer | Counts as a user. |
| User that is an animation value | Counts as a user. |
| Fill and stroke of one element share a gradient, one is the target | Forks. |
| Paint inside a `<use>` definition | Read-only from the instance. |
| Geometry remap on a shared gradient | Forks first. |
| Last user dropped | Gradient removed; undo restores it. |
| Reference cycle or over-budget fan-out | Read-only; nothing is deleted. |
| Gradient named by a stylesheet rule that matches nothing, or by an animated `href` | Forks; never deleted. |

### Operations

All operations live in `donner/editor/PaintServerEditing.h`, take the `EditorApp`, and return
`Applied`, `NoChange`, `ReadOnly`, or `InvalidRequest`. Every applied operation records exactly one
whole-document undo entry. Analysis reads the applied document, so an operation is refused with
`InvalidRequest` while an earlier edit is still waiting to be applied.

- `SetPaintType`: none, solid, linear, or radial. A new gradient uses `userSpaceOnUse` in the
  element's local space, spanning its local bounds (horizontal for linear, centered for radial),
  one per selected element. Stops come from the previous gradient when switching type, otherwise
  from the previous color fading to white (black for light colors).
- Stop operations (`AddGradientStop`, `MoveGradientStop`, `RemoveGradientStop`,
  `SetGradientStopColor`, `SetGradientStopOpacity`, `ReverseGradient`) keep at least two stops. A
  stop edited in place gets the new value in its inline style when its inline style or a stylesheet
  rule declares the property, so the value overrides any normal declaration (an `!important` stop
  rule still wins); otherwise the value goes in the presentation attribute.
- Geometry operations (`SetLinearGradientEndpoints`, `SetRadialGradientGeometry`,
  `SetGradientTransform`, `SetGradientSpreadMethod`) write values in the gradient's own units.
  `SetGradientTransform` writes `gradientTransform`, unless CSS may style the transform as above;
  then it writes an inline `transform` with a zero `transform-origin`, which overrides normal
  rules. An `!important` rule that sets the gradient's transform or origin makes the edit
  read-only, since no write could take effect.
- `RemapGradientForElement` keeps a gradient visually attached to a shape or path whose local
  geometry changes by an affine map. For `userSpaceOnUse` it composes the map into the gradient
  transform; for `objectBoundingBox` it re-expresses the map relative to the new bounding box, so a
  pure box resize needs no transform at all. Other elements, such as groups and text, return
  `InvalidRequest`, since their bounding box is not their own geometry.

- `MakeLocalGradientCopy` turns a read-only gradient into an editable copy for the selection when
  the reason is a template chain the index cannot follow (a cycle or an over-budget fan-out) or a
  template chain that ends in another document; the copy flattens the chain's local part.
- `DescribeSelectionPaint` reads the first selected element's gradient for display: stops resolved
  through `href` templates, units, spread method, and linear or radial geometry.

### Fill and stroke popup

The toolbar fill and stroke swatches open a popup whose state lives in `PaintPopupController`,
which calls only the operations above.

- **Paint type row.** None, Solid, Linear, and Radial buttons show the selection's paint. A mixed
  selection lights no button and labels the ramp Mixed; choosing a type applies it to every
  selected element, each getting its own gradient. Switching from a gradient back to solid keeps the
  first stop's color. Without a selection only None and Solid apply, to new elements.
- **Ramp.** The preview bar is an SVG rendered by Donner on the auxiliary preview lane, over a
  checkerboard, with a marker per stop. Clicking the ramp adds a stop; dragging a marker moves it;
  dragging it more than 24 pixels above or below the ramp and releasing removes it, keeping at
  least two stops. The selected stop has a color picker, an opacity slider, and a position field.
  Reverse and, for linear gradients, an angle field sit below; an Options disclosure holds the
  spread method and the radial focal point. The angle is measured in the gradient's own units and
  ignores `gradientTransform`. While a new preview renders, the ramp keeps showing the last one; a
  preview that fails to render is not requested again. When the selected objects show different
  gradients they share no stops, so the ramp reads Mixed and only the type row applies.
- **Read-only.** The popup shows the reason and disables the type row. A paint inside a `<use>`
  definition offers Edit Definition, which enters the definition; a template chain the index
  cannot follow or one that leaves the document offers Make Local Copy, unless the document has
  rules the users query cannot see, such as an imported stylesheet, since one could name the
  copy's new id.
- **Keys.** X switches the active swatch between fill and stroke, Shift+X swaps the two paints, D
  restores a white fill and black stroke, and `/` sets the active paint to none. D and `/` change
  nothing, not even the active paint, when the selection's fill or stroke is read-only. While
  other edits are still queued, D and `/` set the style directly, since the paint cannot be
  classified until those edits apply.
- **Renderer handoff.** The popup reads and edits the document only on frames where the toolbar
  may edit paint. Clicks and drags made while the renderer owns the document are kept in order
  and applied on the next frame that may; a newer value of the same slider or drag replaces a
  pending one, and a discrete edit is never replaced. Each kept edit applies only to the document,
  selection and paint it was made on: if any of them changed, or the popup closed, it is dropped.
  The popup re-reads the document before applying each one, and if the renderer turns busy again
  the rest wait for the next idle frame. At most 16 wait: a full queue first drops a pending
  slider value, and a click that still finds no room is refused with a notice in the popup.
  Selecting other objects ends a slider or picker edit in progress, which then edits nothing
  until it is released.
- **Undo.** `EditorApp` undo gestures merge every edit applied while one is open into one entry.
  A marker drag, a picker or slider drag, a type switch, and each stop add or remove are one undo
  step; a drag that ends by removing its stop is one step. Undo or redo in the middle of a gesture
  first records the gesture so far as its own step. A document load ends any open gesture, and a
  drag whose stop disappears ends its step.

### Known limitations

- **Structural selectors.** Creating the root `<defs>`, inserting a copy, or deleting a gradient
  whose last user moved away changes sibling positions. Rules using structural pseudo-classes such
  as `:first-child` or `:nth-child()`, or sibling combinators, can then match different elements
  than before. The sharing rule holds for references, not for such selectors.
- **Animations placed elsewhere.** An animation element outside the gradient that targets it
  through `href` keeps animating the original. It is not carried to a copy, so a forked copy shows
  the gradient's static values. Animation children of the gradient or its stops make a copy
  read-only instead.
- Rules that would match a copy only by its new id are not considered; new ids avoid ids that
  references name, not ids that selectors name.
- **Incomplete index.** When the users query is over its budget or the document has stylesheet
  rules it cannot read (commonly an `@import`, such as a web font), gradient edits and switching to
  a gradient are read-only, but solid and none paints stay editable, and an element showing a
  gradient can still switch to solid or none. These writes only repoint the selected elements and
  no gradient is deleted. An unseen `!important` rule can still override such a write, so it may
  have no visible effect.

## Security and Privacy

Documents are untrusted input. The users query charges element visits, references, animation
values, and stylesheet matching during its walk against the editor's focus traversal work budget,
bounds template chains by the focus traversal depth limit, detects `href` cycles, and degrades to
read-only rather than running unbounded. Users are looked up through a gradient-to-references
map, so the `href` closure is linear in the references it visits. Classification also matches the
selected elements, and the definition subtree of a selected `<use>` (capped at the focus
traversal element limit), against the stylesheet; that work is bounded by those element counts
times the rule count and is not charged. No operation follows external references; they are
read-only. All writes go through DOM APIs and the editor command queue, never source string
surgery.

## Testing and Validation

`//donner/editor/tests:paint_server_editing_tests` drives every operation through `EditorApp` the
way tool tests do:

- One named test per row of the sharing rule table, plus tests for computed stop copies, refused
  copies of animated gradients, unchanged values, and a second edit before the first is applied.
- Undo and redo round trips that assert the exact document source before and after.
- Reopen-and-render equality for created and forked gradients, and a comparison of a created
  gradient against a hand-written equivalent, using the canonical bitmap comparison with identity
  parameters.
- Users query coverage for every reference kind, losing cascade declarations, custom properties,
  `href` chains, and cycles.
- `objectBoundingBox` coverage for stop edits, endpoint edits in bounding box units, and remapping.
- New ids that would capture a dangling reference: from a paint fallback, an `href` template, and
  a stylesheet rule, each checked by rendering the dangling user before and after; and from an
  animation value, a custom property, and an animation element's `href` target, checked by the
  id the copy receives.
- A document whose `@import`ed rule paints with the gradient: the import applies, gradient edits
  and gradient creation are refused, solid paint stays editable, a gradient user can switch to
  solid without the gradient being deleted, and the imported user keeps rendering the same.
- A `<style>` edit through the incremental source path keeps the rule user visible to the users
  query.
- A copy of a gradient without a transform gets no transform, even when an unrelated rule
  declares one.
- Copy fidelity through an `href` chain with invalid enum and length values, a stop source whose
  content has no stops, and a transform from a stylesheet rule with `transform-origin`, each
  compared by rendering before and after an edit with no visible effect.
- Transform writes over a normal stylesheet rule, refusal under an `!important` one, and remapping
  limited to geometry elements.

`//donner/editor/tests:paint_popup_controller_tests` covers the popup state through `EditorApp`,
asserting the document source and the undo entry count: type switches, mixed and multiple
selections, the three sharing cases (one of two users forks, all users edit in place, stylesheet
paint gets inline style), marker drags and removal, continuous edits, read-only actions, and the
ramp preview source. `//donner/editor/tests:editor_shell_tests` drives the popup with replayed
mouse and keyboard input for gradient editing, a mixed selection, the paint keys, and a solid
picker drag, and captures the popup for inspection. The editor-control tests drive `paint_command`
through a type switch and every stop edit, a fork, and argument errors.

`//donner/svg/tests:svg_tests` covers `svg::AnimatedAttributeValues`,
`svg::HasAuthorStyleRulesOutsideQueries`, and `SVGGradientElement::authoredGradientTransform`.
