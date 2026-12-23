# Donner SVG 2 test suite

SVG/PNG pairs for SVG 2 behavior that `third_party/resvg-test-suite` does not cover. Together, the
two suites test conformance with the
[SVG 2 Candidate Recommendation of 6 October 2026](https://www.w3.org/TR/2026/CR-SVG2-20261006/) and
the specifications it depends on.

## Adding a case

- Follow the resvg style: `tests/<chapter>/<feature>/<case>.svg` with a same-name PNG, a 200x200
  `viewBox`, a short `<title>`, green for the correct result, red for a wrong one, and the black
  image frame.
- Put the specification link in `<desc>`. Link to the dated version, not to a draft that changes.
- Test one behavior per case.
- Do not repeat a case that the resvg suite has. Do add an edge case that it misses.
- To supersede a resvg case whose reference does not follow the specification, use the same path as
  that case. Leave the upstream files unchanged.

## References

The PNG is Donner's own rendering, 500x500, made once the behavior is implemented. Before you add
it, check the image against the specification text that the case links to. The case and its PNG land
in the same change as the fix.
