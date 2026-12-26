# DOM Element Lifetime {#DomElementLifetime}

Public `SVGElement` values are lifetime-aware handles, not owning copies of
element data. Each handle retains the document state and records the entity
generation observed when the handle was created.

Attached nodes are owned by the document tree. When a node is removed, Donner
keeps the detached subtree alive while any public handle can still reach an
element in that subtree. This matches DOM behavior: user code can remove an
element, keep the `SVGElement`, mutate it while detached, and insert it again.

An element that was created with the SVG API and never inserted works the same way. Donner frees it,
with everything inside it, when the last `SVGElement` handle to a node of that tree goes away, or
when the last node with a handle leaves the tree, for example through `remove()`. Insert it into the
document, or keep a handle.

An `xml::XMLNode` is not a handle and keeps nothing alive. If you hold an `XMLNode` to a node inside
a removed or never-inserted tree, also keep an `SVGElement` handle to a node of the same tree. An
`XMLNode` must not be used after its node was freed. Donner detects most such uses and stops the
program with a message, but not all of them. A tree whose root was created as an `XMLNode`, and that
was never inserted, stays until the document is destroyed.

Detached subtrees become collectible only after all of these are true:

- The subtree is no longer attached to the document tree.
- No public `SVGElement` handle retains a node in the subtree.
- No render snapshot or observer epoch is deferring detached-node collection.

`NodeLifetimeComponent` stores the generation, external-reference state, and
detached-root metadata for each node. `NodeLifetimeCollector` destroys detached
roots once the retained handles and snapshot deferrals are gone. The document also defers
collection while it prepares a frame, applies a source edit or calls a resource loader, so a handle
released in a callback does not free a node that is in use. Such a node is freed by a later
collection.

If the last handle to a never-inserted tree goes away while another thread reads the document, the
next collection looks at the root of every never-inserted tree. The total cost is therefore the
number of such releases times the number of never-inserted trees that are still held. In an
optimized build, one collection takes about 1.3 ms with 40,000 of these trees. Inserted elements do
not add to it.

## Reference Resolution

Detached nodes are absent from graph traversal and render lookups. ID and
resource resolution should prefer attached document-tree state; a stale detached
entry must not keep rendering as if the node were still in the graph.

## Diagnostics And Budgets

Detached-node diagnostics report queued roots, roots retained by public handles,
roots retained by snapshot or observer epochs, and the last collection pass.
Use these counters to distinguish correct retention from a real leak.

Performance budget capture:

```sh
bazel test -c opt //donner/benchmarks:dom_lifetime_perf_capture --test_output=all
DOM_LIFETIME_BENCH_ENFORCE_BUDGETS=1 \
  bazel test -c opt //donner/benchmarks:dom_lifetime_perf_capture --test_output=all
```

The strict budget is a release gate for making concurrent DOM behavior the
default.
