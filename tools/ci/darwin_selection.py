"""Map the existing affected build and test selection to its Darwin variants."""

import json
import os
import sys


def root_query(fallback, affected):
    roots = ["//..."] if fallback else affected.split()
    if not roots:
        raise ValueError("Empty Darwin target selection")
    root_set = "set(" + " ".join(json.dumps(label) for label in roots) + ")"
    manual = r"(\[|, )manual(, |\])"
    return (f"let input = {root_set} in "
            f"let roots = $input except attr(tags, '{manual}', $input) in "
            'let expanded = (kind(".* rule", $roots) except kind("test_suite rule", $roots)) '
            'union tests($roots) in '
            f'$expanded except (kind("(package_group|toolchain_type) rule", $expanded) '
            f"union attr(tags, '{manual}', $expanded))")


# Tag of a rule with no Darwin counterpart (build_defs/ci_darwin.bzl LINUX_ONLY_TAG); the Darwin
# finalizer declares none for it, so the selection must not request one.
LINUX_ONLY_TAG = "ci-linux-only"

DARWIN_REQUIRED_CC_TEST_TAGS = frozenset({
    "resources:local_gpu:1",
    "launches-browser",
    "editor-wasm-check",
    "requires_desktop_session",
    "requires_metal_toolchain",
    "requires_shader_validation",
})

DARWIN_REQUIRED_CC_TEST_PREFIXES = (
    "//donner/gpu/metal/",
    "//donner/gpu/metal:",
    "//donner/gpu/shader/",
    "//donner/gpu/shader:",
    "//donner/editor/gui/",
    "//donner/editor/gui:",
    "//donner/editor/wasm/",
    "//donner/editor/wasm:",
    "//donner/svg/renderer/geode/",
    "//donner/svg/renderer/geode:",
    "//donner/svg/renderer/wasm/",
    "//donner/svg/renderer/wasm:",
    "//tools/ci/",
    "//tools/ci:",
)

DARWIN_REQUIRED_CC_TEST_NAME_SUBSTRINGS = (
    "macos",
    "darwin",
    "coretext",
    "resource_delivery",
    "shader_projection",
    "no_wgpu_archive",
)

PORTABLE_CC_TEST_RULE_CLASSES = frozenset({
    "cc_test",
    "_donner_multi_transitioned_test",
    "_donner_transitioned_cc_test",
    "_donner_threading_disabled_test",
})


def _attribute_by_name(rule, name):
    return next((item for item in rule.get("attribute", []) if item.get("name") == name), None)


def _target_compatible_with_values(rule):
    attr = _attribute_by_name(rule, "target_compatible_with")
    if not attr:
        return []
    values = list(attr.get("stringListValue", []))
    selector_list = attr.get("selectorList") or {}
    for element in selector_list.get("elements", []):
        for entry in element.get("entries", []):
            if "label" in entry:
                values.append(entry["label"])
            values.extend(entry.get("stringListValue", []))
    return values


def _is_darwin_required_cc_test(rule, tags):
    if DARWIN_REQUIRED_CC_TEST_TAGS.intersection(tags):
        return True
    label = rule["name"]
    if label.startswith(DARWIN_REQUIRED_CC_TEST_PREFIXES):
        return True
    if any("macos" in value.lower() for value in _target_compatible_with_values(rule)):
        return True
    if ":" in label:
        target_name = label.split(":", 1)[1].lower()
        if any(token in target_name for token in DARWIN_REQUIRED_CC_TEST_NAME_SUBSTRINGS):
            return True
    return False


def darwin_variants(labels):
    """Vendor code enters the Darwin configuration through its consuming targets."""
    return (variant(label) for label in labels if not label.startswith(("//third_party:", "//third_party/")))


def darwin_roots(rules, *, portable_cc_tests=True, include_threading_disabled=True):
    """The labels of the queried rules that have Darwin counterparts.

    `rules` are the `rule` objects of the streamed jsonproto query, with their tags and
    `target_compatible_with` attributes. When `portable_cc_tests` is False, portable CPU-only
    C++ tests (`cc_test` and the Starlark transitioned test wrappers in
    `PORTABLE_CC_TEST_RULE_CLASSES`) are skipped while all non-test rules, non-C++ tests, and
    Darwin-specific/GPU/browser/Wasm C++ tests are kept. The skipped portable tests continue to run
    on ARM64 Linux in the same `unified` invocation, and full Darwin runs still execute them on
    `main` pushes and fallback/`//...` pull requests. When `include_threading_disabled` is False,
    rules tagged `threading_disabled` (`ci_no_threads_*` variants) are skipped as well; they run
    on `main` pushes and fallback/`//...` pull requests.
    """
    for rule in rules:
        tags_attr = _attribute_by_name(rule, "tags")
        tags = tags_attr.get("stringListValue", []) if tags_attr else []
        if LINUX_ONLY_TAG in tags:
            continue
        if not include_threading_disabled and "threading_disabled" in tags:
            continue
        if not portable_cc_tests and rule.get("ruleClass") in PORTABLE_CC_TEST_RULE_CLASSES:
            if not _is_darwin_required_cc_test(rule, tags):
                continue
        yield rule["name"]


def variant(label):
    if label.startswith("//") and ":" in label:
        package, name = label.split(":", 1)
        if name:
            return f"{package}:ci_darwin_{name}"
    raise ValueError(f"Expected a main-repository rule label, got {label!r}")


def _affected_targets(environ):
    if environ.get("TARGETS_AFFECTED_OVERFLOW") == "true":
        runner_temp = environ["RUNNER_TEMP"]
        with open(os.path.join(runner_temp, "affected-targets", "affected-targets.txt"),
                  encoding="utf-8") as handle:
            return handle.read()
    return environ["TARGETS_AFFECTED"]


if __name__ == "__main__":
    if sys.argv[1:] == ["query"]:
        fallback = os.environ["TARGETS_FALLBACK"] == "true"
        print(root_query(fallback, "" if fallback else _affected_targets(os.environ)))
    elif sys.argv[1:] == ["variants"]:
        incremental_pr = (
            os.environ.get("GITHUB_EVENT_NAME") == "pull_request"
            and os.environ.get("TARGETS_FALLBACK") != "true"
            and os.environ.get("TARGETS_AFFECTED") != "//..."
        )
        rules = (json.loads(line)["rule"] for line in sys.stdin)
        for label in darwin_variants(darwin_roots(
            rules,
            portable_cc_tests=not incremental_pr,
            include_threading_disabled=not incremental_pr,
        )):
            print(label)
    else:
        sys.exit("usage: darwin_selection.py query|variants")
