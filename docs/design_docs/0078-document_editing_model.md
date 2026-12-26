# Design: One Document Model for DOM and Source Editing

**Status:** In Progress. Milestone 1 parity tests and fuzzer are in place; unified attribute, text,
error, source-view, and undo milestones remain.
**Author:** Claude Opus 5.6
**Requested by:** Jeff McGlynn
**Created:** 2026-12-25

## Summary

Donner stores the content of a document in up to three places: the source text, the XML tree, and
the typed SVG state (lengths, paths, style, text). Each kind of edit updates these places one after
the other, with its own code. When one step is missed, refused or done differently, the copies
disagree, and the next edit works from wrong data.

This design replaces that with three rules:

1. **The tree is the document.** Attributes, text and child order are stored there and nowhere
   else. Typed SVG state is a cache that one function computes from the tree.
2. **Source text is an optional view of the tree.** Only programs that show and edit source, such as
   the editor, attach it. It lives in its own library.
3. **An edit is checked completely before it changes anything.** It then either happens everywhere
   or not at all.

Editing in both directions stays: typing in the source updates the live elements, and canvas edits
change only the bytes they must. A program that embeds Donner gets a DOM without source text, and
can still write the document out as SVG when it asks to.

The aim is less code, not another layer. Each milestone deletes the mechanism that it replaces.

## Goals

- **Remove the cause, not the symptoms.** The 70 issues under [Evidence](#evidence) fall into six
  groups. This design removes the mechanism behind each group, and adds a test that fails if the
  copies ever disagree again.
- **Keep structured, two-way editing.** Comments, formatting, quote style and untouched bytes
  survive every canvas edit. Elements keep their identity while the user types.
- **An embedded mode without source editing.** A document can be loaded, changed and drawn without
  keeping its source text or any source positions. DOM edits never edit text in place.
- **Export later.** An embedded document can be written as SVG at any time, and can be opened for
  source editing after that.
- **Little cost outside the editor.** Programs that do not edit source link no source-editing code.
  Programs that do not export link no writer. The size of non-editor products does not grow at any
  milestone, and drops where they link edit code today.
- **No full read of the document for an ordinary edit.** The exceptions are listed under
  [The source view](#the-source-view).

## Non-Goals

- Rewriting the ECS, the style system, the renderer or the compositor.
- Fixing editor bugs with other causes: keyboard input, inspector fields that hold old values,
  clipboard references, and frame scheduling. [Not covered](#not-covered) lists them.
- Editing HTML, or XML that is not SVG.
- Collaborative editing.
- Byte-exact export from a document that was loaded without its source.
- JavaScript. The DOM rules here are what a script binding needs, but the binding is separate work.

## Next Steps

- Start Milestone 2 once prerequisite DOM text/clone changes land: add an internal typed-value store
  for the parser, unify attribute application per element family, route typed setters through
  `setAttribute`, and align typed-setter precedence with attributes alongside the editor's
  style-transform drag update.

## Implementation Plan

Each line below a milestone is one commit or more. No milestone leaves an old and a new mechanism in
use for the same kind of edit on `main`. An issue is listed where it can be closed; closing it still
takes a test that follows its steps. #3698 is in the table and is fixed outside this plan, by #3690.

- [x] Milestone 1: One test that finds every disagreement
  - [x] Add `document_parity_tests`: apply an edit, read the resulting source from scratch, and
        compare the tree, the typed state and the text of both documents
  - [x] Add `document_parity_fuzzer`: random sequences of source and DOM edits with the same check
  - [x] Add each open issue of the evidence table and each edit under
        [Edits that need care](#edits-that-need-care) as a case. List known failures by issue
        number; the list may only get shorter
- [x] Milestone 2: One way to set an attribute
  - [x] Give the parser an internal function that stores a typed value. Today it calls the public
        setters, which would otherwise write the attribute that is being read
  - [x] One `applyAttribute` per element type for loading, `setAttribute`, `removeAttribute` and
        source edits; removing an attribute restores the default
  - [x] Typed setters go through `setAttribute`, so the source changes too
  - [x] As the last step and alone: typed setters get the precedence of an attribute
  - [x] Delete `ReapplyTypedAttribute`, the attribute routers and `DemoteEditedPatternLength`
  - [x] Closes #3269, #3278, #3280, #3309, #3679
- [x] Milestone 3: Text only in the tree
  - [x] First make the code that walks children accept text, white space and comments, with no
        change in behavior (see [Text in the tree](#text-in-the-tree))
  - [x] Keep text in the tree at load; one `applyContents` for text, `<style>` and descriptive
        elements; delete `TextInTreeTag`, the stored-text readers in `SVGDocument.cc` and
        `ElementClone.cc`, and the copying between typed state and tree
  - [x] Closes #3411, #3501, #3568, #3604, #3634, #3691, #3705
- [x] Milestone 4: Errors before changes
  - [x] SVG DOM methods check their arguments first and return `DomError`, including selectors, text
        queries, `getPointAtLength` and `CreateElement`
  - [x] Inserting an element of another document adopts it, or #3458 stays open for that case
  - [x] The writer in its own library under `donner/base/xml`, used by `WriteSvg` and, until
        Milestone 5, by `XMLDocument::insertNode`; delete `XMLNode::serializeToString`, which leaves
        out attributes that it cannot write
  - [x] Closes #3457, #3459, #3704 (#3458 stays open for cross-document adoption)
- [ ] Milestone 5: Source view, as one stack of pull requests
  - [ ] `TreeChange` and `TreeObserver`; `xml::XMLNode` uses them too
  - [ ] The view with lengths, compared with today's anchors in tests only
  - [ ] `ParseSVG` keeps no source and no positions; `SourceView::Open` for the editor
  - [ ] Canvas edits through the view
  - [ ] Source edits and drafts, with saving, viewport export, recording and the style menu
  - [ ] Delete the anchors of `XMLSourceStore`, the five reparse scopes, shape matching,
        `unreparsedSpans` and `ReconcileWholeTextSource`
  - [ ] Restore the three `--forbid=` entries in `//tools/ci:native_shipped_symbol_absence_test`
        (`SVGDocument::setElementAttribute`, `SVGDocument::removeElementAttribute`,
        `XMLDocument::setAttribute`) once `SourceView` separates source editing from `donner_svg`
  - [ ] Closes #3273, #3279, #3296, #3328, #3409, #3410, #3429, #3494, #3500, #3502, #3583, #3584,
        #3611, #3631, #3639, #3703, #3704, #3706, #3707, #3708, #3709
- [ ] Milestone 6: Every document in the editor has a source view
  - [ ] `SourceView::Attach` for documents that were loaded without source or built by code
  - [ ] Delete the editor's branches for documents without source
- [ ] Milestone 7: Undo as text changes
  - [ ] Undo entries and pending writebacks hold text changes; delete source snapshots and element
        paths
  - [ ] Closes #3295
- [ ] Milestone 8: Finish
  - [ ] Lower the size limits of the shipped products to the measured values
  - [ ] Rewrite [Structured Source Editing](../structured_source_editing.md) and shorten this
        document

## Evidence

The search covered all issues from #1900 on that name the DOM, the source, an attribute, text, undo
or the editor. 70 of them are cases of an edit leaving the copies in different states, or of the
same edit having two implementations. The groups are symptoms; the three rules above address what
they share. Issues in **bold** are open.

| Group | Count | Issues |
| ----- | ----: | ------ |
| **The source, its positions and the tree separate.** | 22 | #1973, #3268, #3272, **#3273**, **#3296**, **#3328**, #3351, **#3409**, **#3410**, #3466, #3473, #3478, #3485, #3486, **#3494**, **#3502**, **#3583**, **#3584**, **#3611**, **#3631**, **#3703**, **#3706** |
| **An attribute has several owners.** The parser, `setAttribute` and the typed setters store a value in different ways. | 20 | #2105, #2447, #2463, #2464, #2465, #2472, #2609, #2616, #2621, #2623, #2726, #2862, #3257, **#3269**, **#3278**, **#3279**, **#3280**, **#3309**, #3359, **#3604** |
| **Text is stored twice, or not in the tree.** Loading drops text and comments that a later read of the same source keeps. | 9 | #3317, #3330, #3354, **#3411**, **#3501**, **#3568**, **#3634**, **#3691**, **#3705** |
| **`xml::XMLNode` changes the tree without the SVG layer.** | 7 | #3287, #3305, #3403, #3422, #3425, **#3429**, **#3500** |
| **An edit stops halfway, or does not report what it did.** | 7 | #3331, **#3457**, **#3458**, **#3459**, **#3639**, #3698, **#3704** |
| **Undo, writeback and the source pane keep their own version of an edit.** | 5 | #1978, #1983, #2007, #2285, **#3295** |

The code shows the same picture:

- `XMLDocument::applySourceEdit` picks one of five reparse scopes, each with its own rules. If the
  chosen scope cannot read the new text, the source has already changed and the tree stays behind.
  `unreparsedSpans` then records where the two disagree.
- `SVGDocument.cc` tags elements with `TextInTreeTag` to know which of two copies of a text is
  newer.
- After some edits of the whole text, the editor reads the whole source again to check that its own
  incremental result is right, and replaces the document if tag names, ids or structure differ
  (`ReconcileWholeTextSource` in `SourceSync.cc`).
- `setX` on a `<rect>` stores the value with a precedence above every style rule, and leaves the
  attribute as it was. A later `setAttribute("x", ...)` stores its value below that, so it has no
  effect.

Fixing these one at a time does not converge. The number of cases is roughly the number of ways to
edit, times the copies to update, times the ways a step can fail. Each fix handles one combination.

### What works and stays

- One parser reads whole documents and fragments. Its limits and its fuzzers stay.
- Canvas edits in the editor go through one command queue. That stays.
- A source edit rebuilds a small part of the document, and elements survive it.
- Canvas edits keep the formatting of everything they do not touch.

### Not covered

These have other causes, and this design does not claim them: stale inspector fields (#3513, #3533),
the 511-byte text field (#3506), clipboard and rename references (#3117, #3118, #3511), refused
pastes without a message (#3534), closing without a question (#3602), keyboard handling (#1961,
#1971, #1972), the memory of elements that are never inserted (#3413), and values
that an animation overwrites (#3401, #3402).

## Proposed Architecture

```mermaid
flowchart LR
  subgraph core["Every product"]
    loader["Loader"] --> tree["Tree<br/>attributes, text, order"]
    dom["SVG DOM"] -->|"check, commit"| tree
    tree -->|"applyAttribute, applyContents"| typed["Typed SVG state<br/>(cache)"]
    typed --> render["Style, layout, drawing"]
  end
  subgraph editor["Only if used"]
    pane["Source pane"] <--> view["Source view<br/>text and lengths"]
    writer["SVG writer"]
  end
  view <-->|"TreeChange"| tree
  tree --> writer
```

Arrows into the core come from outside it. The core does not know the source view or the writer; it
calls an interface that is empty unless a view is attached.

### The tree and the typed state

An attribute has one value: the text in the tree. `applyAttribute(element, name)` reads it and sets
the typed state, or restores the default if the attribute is gone. Loading calls it for each
attribute. So does every later change, so an edited document and a freshly loaded one cannot take
different paths.

A typed setter such as `setX(5)` writes the text `5` to the attribute, and the typed value follows
from it like for any other change. If measurement shows that parsing matters while dragging, the
setter can store its value directly; a test for each setter already checks that both ways agree.

Attributes that are not presentation attributes, such as `width` of a `<pattern>`, do not take part
in the cascade, so a style rule never replaces them.

Animated values stay in their own layer above this one. They never change the tree.

A value that cannot be used, such as `width="abc"` or a style sheet over its size budget, is not an
error. The text is stored, the typed state is what loading the same text would give, and a warning
is reported. So updating the typed state cannot fail after the tree has changed.

### Text in the tree

Text, white space and comments become ordinary nodes. Code that assumes only elements has to change
first:

- `HasNoStructuralChildren` in `PaintSystem.cc` would count white space, and a gradient written as
  `<linearGradient href="#a"> </linearGradient>` would lose the stops it inherits.
- A comment inside `<style>` is an error today. It has to be skipped.
- `ShadowTreeSystem` would create an entity for each white space node and reach its limit sooner.
- `RendererDriver` treats `<g> </g>` as having children.
- The node limit counts text for source edits but not at load. One rule must hold for both, and it
  counts only nodes that are in the document (#3502).

### Changing the tree

There are six changes: set attribute, remove attribute, insert node, remove node, replace the text of
one text node, and replace an element while keeping its children. The last one is for a renamed tag
or a changed `xmlns`, because the type of an element is fixed when it is created. That element gets
a new identity; its children keep theirs. A move is a removal and an insertion in one group. A group
is one edit.

```cpp
/// Something that must follow the tree, such as the source view.
class TreeObserver {
public:
  /// Decide whether the group is possible and prepare it. Changes nothing visible. May add changes
  /// of white space next to the nodes in the group, such as the indentation that a move carries.
  virtual Expected<void, DomError> check(std::vector<TreeChange>& group) = 0;
  /// Make the prepared changes. Cannot fail.
  virtual void commit() = 0;
};
```

1. Check the arguments, the limits and the names, each change against the result of the ones before
   it. A bad argument returns a `DomError`.
2. If an observer is attached, call `check`. It reserves the memory that `commit` needs. The limits
   are checked again if it added changes.
3. Change the tree, update the typed state, call `commit`, and raise the document revision once.

`xml::XMLNode` uses the same function, so there is no second way to change a tree that belongs to an
SVG document. SVG code does not depend on source editing: the tree calls the observer, and the SVG
layer registers `applyAttribute` and `applyContents` for its elements. The lifetime of removed nodes
stays with the node collector and is not part of this interface.

### Embedded mode

| | Embedded | With a source view |
| --- | --- | --- |
| Source text and positions | not kept | kept |
| DOM edit | changes the tree | changes the tree and the affected bytes |
| Source edit | not available | available |
| Export | `WriteSvg(document)` | the source text itself |
| Comments, processing instructions, document type | dropped at load | kept |
| Entity references | replaced by their text | kept |

```cpp
// Embedded. The input text can be freed after this call.
auto document = SVGParser::ParseSVG(text, warnings);
document.svgElement().setAttribute("width", "20");
Expected<std::string, WriteError> svg = WriteSvg(document);

// Editor.
auto source = SourceView::Open(text, warnings);      // From text.
auto source = SourceView::Attach(std::move(document));  // From an embedded document.
```

`WriteSvg` writes the tree without adding white space, since white space can change how text is
drawn. If a value cannot be written as XML, it returns an error; it never leaves the value out. The
result loads to an equal document. Entity references are written as the text they stand for.

Attributes that the load options remove, such as those covered by `disableUserAttributes`, are not in
the tree and so not in the export.

`Attach` writes the document and uses that text as the source. Every document in the editor
therefore has a source view, and the editor needs no second path for documents that were built by
code.

### The source view

The view holds the text and, for each node, only **lengths**: of the opening tag, of the closing
tag, and of the node as a whole. The tree has a node for every byte inside the root element,
including white space and comments. What stands before and after the root (a byte order mark, the XML
declaration, comments, white space, and anything after the point where the parser stops) is held as
document-level pieces. All of them in order are the file.

A position is the sum of the lengths before it. It is calculated when needed and never stored, so it
cannot go stale. An edit changes the lengths of the nodes it touches and the totals of their
ancestors. Today each edit moves every later anchor in the document. The position of an attribute
comes from reading its opening tag, which is short, so attributes store nothing. Style rules keep
offsets inside their own `<style>` text, and the view turns them into positions in the file.

**Canvas to source.** `check` works out the new bytes for each change:

- Setting an attribute replaces the characters between its quotes. A new attribute goes at the end
  of the tag. Removing one also removes the space before it.
- Replacing the text of one text node leaves neighboring CDATA sections and references as they are.
- Inserting into `<g/>` writes it as `<g></g>` first.
- Removing a node removes its bytes. The view keeps them with the removed node, so inserting the
  node again puts back exactly what was there, without parsing. If the removed node is edited, or a
  prefix means something else at the new place, the view drops them and uses the writer.
- Moving or removing a node takes the white space of its line along. Inside an element that draws
  its white space, it does not (#3410).
- Inserting a new node uses `WriteSvg` for the node.

**Source to canvas.** The source pane may hold text that the document has not accepted. Each such
place is a **draft**: a range of the document and the text shown instead of it. All edits use the
same steps:

1. Find the smallest run of sibling nodes that contains the edit. Extend it over text nodes next to
   it, and so that it cuts no draft in half.
2. Read the run **as the pane shows it**, drafts included, as element content. A child whose bytes
   did not change is passed over without reading it, but only if the reader stands between two nodes
   at the first byte of the child. A child with a draft that growing cannot repair (any other error
   in step 3, or a limit) and that the edit does not touch is passed over as the document has it,
   and the draft stays.
3. If the text closes an element that it did not open, or if the reader is inside anything when the
   text ends (an element, a tag, a quoted value, a comment), use the parent as the run and repeat.
   Any other error stops here.
4. If the text is well formed, check the limits, then commit the difference as one group of tree
   changes. Nodes that were passed over stay the same nodes. So does an element whose opening tag was
   edited, unless its name or namespace changed.
5. Otherwise the edit stays a draft. Its range is only the changed bytes, not the run. Drafts that
   touch become one. A draft whose text equals that of the document is removed.
6. After an accepted change, from either side, or a removed draft, try the remaining drafts again
   until none is accepted. While the user types, this waits for a pause. Above a fixed number of
   drafts, neighbors are merged.

Reading only the run is enough because the reader is between two nodes at its start and at its end,
so it reads the rest of the file as before.

Step 2 is what repairs drafts. When both ends of a renamed tag pair are typed, the run of the second
edit is the element, and it contains the first. Step 6 repairs those that an edit elsewhere
completes: a typed `-->` is valid text by itself, and it also ends a comment that was opened before.
A draft elsewhere does not get in the way.

A draft does not reach the document. The document keeps its last good state, and its own text always
matches its tree.

- A canvas edit elsewhere is applied, and the draft moves with the text around it.
- A canvas edit that would change or remove bytes inside a draft is refused, with a message, and so
  is its whole group. An insertion exactly at a draft goes behind it.
- Saving uses the exact text of the pane, including a final line break that the pane does not show.
  See [decision 3](#decisions) for text that is not accepted.
- Exporting the viewport and recording a session are refused while there is a draft, as they are
  today.
- A command that makes several changes, such as the text tool, sends them as one group.

#### Edits that need care

Each of these is a case in the parity test.

- **Text that becomes one.** Deleting `<b/>` in `a&l<b/>t;` leaves one text, and `&lt;` is now a
  reference. This is why a run includes the text next to it. Two text nodes in a row, which DOM edits
  can create, count as equal to one text node with both texts.
- **Quotes that move.** Changing `a="1"` to `a='1"` puts the next element inside the value (#3273).
  This is why a child is passed over only between two nodes.
- **An opened comment.** Typing `<!--` before an element can turn everything up to the next `-->`
  into a comment. The run then grows, at most to the whole file. Unchanged children are still
  passed over.
- **Outside the root element.** Only comments, white space and instructions are allowed there, there
  is one root element, and nothing may stand before the XML declaration. An edit here uses the rules
  of the document level and not those of element content.
- **A changed `xmlns`** applies to the elements below it. Those whose type changes are replaced.
- **The document type and its entities** can change any part of the file. Such an edit reads the
  whole file again. A run that is read later uses the declarations and the entity budget of the
  whole document.

Content from an entity that is declared in the file has no bytes of its own. The view treats the
reference as one unit, and a canvas edit inside it is refused with a reason.

### Undo

An undo entry holds the position, the old bytes and the new bytes of each text change. Undo applies
them in reverse. There is no element to look up by path, and no copy of the whole
source per entry. Waiting writebacks, which find elements by path today, hold text changes too.
Selection is restored by position.

The canvas and the source pane have separate histories today, and the focus decides which one an undo
uses. Positions are only right if changes are undone in the order they were made, so the two become
one history (#3295). Positions are those of the pane text, and typing inside a draft is an entry
like any other. Undo of a typed change is a source edit, and undo of a canvas edit is applied as a
canvas edit. Neither is refused because of a draft that a later entry made, since that entry is
undone first.

### What goes away

| Today | After |
| ----- | ----- |
| Five reparse scopes and their checks | One algorithm |
| Anchors for every node and attribute | Lengths per node, only in the view |
| `unreparsedSpans`, `sourceDiagnostic`, `applied` together with a diagnostic | Drafts, outside the document |
| Matching children by shape, by position and by `id` | Unchanged nodes are passed over |
| `TextInTreeTag`, text copied from typed state back to the tree | Text is only in the tree |
| `XMLNode::serializeToString`, which leaves out what it cannot write | `WriteSvg` |
| Parser path and runtime path for typed attributes | `applyAttribute` |
| `revertNodeInsertions` and rollback by reading the source again | A group that is checked first |
| Fallback for documents without a source store | `SourceView::Attach` |
| Source snapshots and element paths for undo | Text changes |

## Binary Size and Memory

Measured at 7993d23ad on Linux arm64 with `--config=linux-binary-size`. Edit code is the sum of the
symbols whose names belong to source edits, anchors, the runtime attribute path and the serializer,
so it is a lower bound: code that was inlined elsewhere is not in it.

| Product | Stripped size | Edit code linked | Share |
| ------- | ------------: | ---------------: | ----: |
| `svg_to_png` | 5,067,824 | 11,628 | 0.2% |
| `donner-cli` | 5,329,320 | 36,648 | 0.7% |
| `svg_tree_interaction` (example) | 4,449,424 | 36,648 | 0.8% |

So there is not much to save outside the editor, and the goal is mostly that nothing is added. The
larger saving is memory. Every loaded document keeps a full copy of its source and positions that
only an editor needs: `donner_splash.svg` has 63 KB of source, 444 elements and 9,174 live anchors.

Rules:

- The source view is its own library, `//donner/svg/source`. Nothing in `//donner/svg` depends on
  it. A dependency audit enforces this, like the one for the public API boundary in
  [0076](0076-svg_facade_boundary.md).
- `WriteSvg` and the XML writer below it are libraries of their own. A program that does not call
  them does not link them.
- The core pays for one pointer per document and one check per change. The interface has two
  functions, and replaces the source callbacks in `TreeMutationContext`.
- The parser must not link the code that writes values as text. This is why Milestone 2 starts with
  an internal function for it. A program links the formatting of a setter only if it calls the
  setter.
- `applyAttribute` also restores defaults, which a program that only loads and draws does not need.
  That part must be separate, so that such a program does not link it.
- `//tools/ci:native_shipped_symbol_absence_test` covers `donner_svg` and `svg_to_png` today. It is
  extended to all products except the editor, and to one example that edits the DOM.
- Each milestone reports the size of each product before and after. The linked-size limits only
  report today (#3326), so the comparison is part of the review until they fail a build.

## Performance

- A canvas edit costs the size of the opening tag plus the depth of the element. Dragging is the
  case to measure: it changes one attribute per frame.
- Typing costs the size of the changed nodes, plus the number of siblings that are passed over.
- Finding a position adds up the siblings before each ancestor. This is linear in a very wide
  element. If measurement shows a problem there, a running total per block of children solves it.
- An unclosed `<!--` or quote makes the run grow, at most to the whole file. While the user
  types, this has a byte limit, and the rest waits for a pause. No nodes are built before the text is well formed.
- The complete tree costs memory for white space and comments. Documents without a source view
  drop comments and the white space that is not drawn.

Benchmarks cover typing, dragging, and removing many children (#3412), on the largest document in
the test corpus and on a flat document at the node limit.

## Security / Privacy

SVG files and typed source are untrusted. The size, depth, node, attribute and entity limits stay,
and apply to a source edit before anything changes. A refused edit costs no more than reading the
edited run.

- Drafts count towards the source size limit.
- Growing a run is limited by the depth limit, and unchanged children are not read again.
- `WriteSvg` escapes text and attribute values and refuses invalid names. This keeps a value from
  becoming markup (#3459). The writer is not a sanitizer: it writes scripts and links that were in
  the input.
- The parity fuzzer and the existing parser fuzzers cover the new code.

## Testing and Validation

Each rule has a test that fails when it is broken. Targets or checks marked *new* do not exist yet,
so until their milestone lands the rule is a design goal and not an enforced guarantee.

| Rule | Target |
| ---- | ------ |
| An edited document equals a fresh load of its source | `//donner/svg/tests:document_parity_tests` (open defects tracked as ratcheted known failures); `//donner/svg/tests:document_parity_fuzzer` (structured attribute, tree, and text edits enabled today; *new* fuzzer gates for arbitrary source edits, trivia moves, typed setters, and raw `XMLNode` edits turn on in Milestones 2-5) |
| A typed setter equals setting the attribute | *new* `//donner/svg/tests:typed_setter_parity_tests`, one case for each setter (Milestone 2) |
| A failed edit changes nothing | `//donner/svg/tests:document_parity_tests` (`Issue3459_SetAttributeRejectsInvalidName`); *new* pre/post tree, source, and revision comparison on refused edits in `//donner/svg/tests:document_parity_fuzzer` (Milestones 4-5, once `DomError` pre-checks and `SourceView` drafts replace in-place `unreparsedSpans`) |
| `commit` cannot fail | *new* `//donner/svg/source/tests:source_view_failure_tests`, which makes `check` refuse at each step and compares the state, and after each `commit` compares the text with the prepared one (Milestone 5) |
| The document is never read whole for an ordinary edit | *new* `//donner/svg/source/tests:source_view_tests` counts the bytes read for each kind of edit, except the listed exceptions (Milestone 5) |
| If the pane loads and is within the limits, there are no drafts | *new* draft-drain check in `//donner/svg/tests:document_parity_fuzzer`, after each step and its retries (Milestone 5) |
| Node lengths add up to the file | *new* length-sum check in `//donner/svg/tests:document_parity_fuzzer` and `//donner/svg/source/tests:source_view_tests`, after each step (Milestone 5) |
| Untouched bytes stay the same | *new* `//donner/svg/source/tests:source_view_tests` (Milestone 5) |
| Undo restores the exact bytes | *new* `//donner/editor/tests:undo_parity_tests` (Milestone 7) |
| Export loads to an equal document | *new* `//donner/svg/tests:svg_writer_tests`, over the test corpus (Milestone 4) |
| Non-editor products have no source view | `//tools/ci:native_shipped_symbol_absence_test` (manual target today); *new* Bazel dependency audit on `//donner/svg/...` (Milestone 5) |

The parity test also runs a case for each open issue in the evidence table that is observable at the
`SVGDocument` / `XMLDocument` layer, listing currently failing issues as ratcheted known failures.
Four open issues in the table cannot be represented solely as document-layer parity cases:

- `#3295` (editor undo path resolution in `EditorApp` / `DocumentSyncController` after source
  insertion): covered in Milestone 7 by `//donner/editor/tests:undo_parity_tests`.
- `#3583` (editor file-save path writing the old document source when the source pane holds
  limit-refused text): lives in `EditorShell` save handling, covered in Milestone 5.
- `#3584` (editor source-pane trailing-newline mismatch queueing a full document reload on the first
  edit): lives in `SourceSync.cc`, covered in Milestone 5.
- `#3457` (umbrella API-shape issue for returning `Expected<..., DomError>` across DOM mutators):
  its concrete behavioral failures are exercised directly by `#3458`, `#3459`, `#3639`, and `#3704`.
  For `#3458`, the in-process non-crashing cases (parsed-document no-ops and `XMLNode` ancestor
  cycles) are covered in `document_parity_tests`; the programmatic-document `UTILS_RELEASE_ASSERT`
  process-abort paths are tracked until Milestone 4 replaces those asserts with `DomError` returns.

Drawing is compared for a sample of the edits, since comparing the typed state is faster and finds
more.

The existing editor replay, source sync and structured editing tests stay and must pass at each
milestone.

## Rollout Plan

- Milestones 1 to 4 land as separate pull requests and are useful without the later ones.
- Milestone 5 lands as one stack, because the source must not have two owners on `main`.
- Files are saved as they are today. This design does not change encodings or compression.
- Fixes for crashes, hangs and lost data do not wait for this design. Other open issues in the table
  are closed by their milestone and not one by one.
- Two changes are visible to programs that use Donner, and belong in the release notes
  (see [Decisions](#decisions)):
  - A value from a typed setter loses to a style rule, as the attribute does.
  - `SVGDocument::source()` and the methods that return `xml::ApplySourceEditResult` move to the
    source view.

## Alternatives Considered

- **Keep fixing cases, and add the parity fuzzer.** Milestone 1 is this. It finds bugs sooner, but
  each new kind of edit still needs its own code for each copy.
- **Make the source text the document**, and turn each DOM edit into a text edit that is read back.
  There is one direction to get right. But every program would keep the text and link the source
  editing code, and each drag step would be parsed. That conflicts with the embedded mode.
- **Read the whole file after each edit and compare.** This is simple and always right, but slow for
  large files, and elements lose their identity where the comparison is ambiguous.
- **Keep anchors and repair them.** Anchors are correct for text that moves, but not for edits that
  change which node owns the text. Most of the first row of the table is that case.

## Decisions

Each of these changes something that users of Donner or of the editor can notice.

1. **Typed setters lose to style rules (Milestone 2).** A value from `setX` has the precedence of the
   attribute, as in browsers. Dragging an element whose `transform` comes from a style rule would
   then not move it, so the editor changes the `style` attribute in that case. Both land together.
2. **`ParseSVG` keeps no source (Milestone 5).** A program that needs `source()` opens a source view.
   Keeping the source by default would leave the cost with every program that never edits it.
3. **Saving text that the document has not accepted (Milestone 5).** Text that is not well formed is
   saved as the pane shows it, with a message, so that no work is lost. Text that a limit refuses is
   not saved, and the save reports the limit (#3583).
4. **One undo history for canvas and source (Milestone 7).** Undo no longer depends on the focus.
5. **Canvas edits stay possible while the source has an error (Milestone 5),** outside the broken
   text. Blocking all of them until the error is fixed would be simpler, but interrupts more.

## Future Work

- [ ] A load option that keeps comments and white space for a later export, once a program needs it.
- [ ] Script bindings (#1238).
