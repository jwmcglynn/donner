"""Tests that also run with threading compiled out.

The native CI package finalizer gives each test listed here a `ci_no_threads_<name>` variant that
builds the test and everything it links with `//donner/base:threading=false`, through a
configuration transition, so the one native CI invocation runs both forms. The listed tests must
pass in both: the compiled-out form runs every task inline on the calling thread.
"""

THREADING_DISABLED_VARIANT_TESTS = {
    "donner/base": ("mutex_tests",),
    "donner/base/tasks": ("default_task_scheduler_tests", "scheduler_api_tests"),
    "donner/benchmarks": ("css_cascade_renderer_options_tests",),
    "donner/editor/tests": (
        "render_worker_inline_tests",
        "render_worker_tests",
        "render_worker_compositing_tests",
        "render_worker_e2e_tests",
        "render_worker_coordinator_tests",
        "rnr_replay_tests",
    ),
    "donner/svg/renderer/tests": ("renderer_options_tests",),
    "donner/svg/tests": ("svg_document_threading_mode_tests",),
    "donner/svg/tool": ("donner_svg_tool_threads_tests",),
}
