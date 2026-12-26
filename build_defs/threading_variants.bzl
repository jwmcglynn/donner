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
        # Geode-only render_worker_{tests,compositing_tests,e2e_tests,coordinator_tests} depend on
        # Geode presentation libraries (requiring //donner/base:geode_requires_threading since
        # #3728). Threaded runs of render_worker_{tests,compositing_tests,coordinator_tests} still
        # parameterize RenderThreadMode::Inline; compiled-out threading=false coverage lives in
        # these TinySkia tests.
        "render_worker_inline_tests",
        "rnr_replay_tests",
    ),
    "donner/svg/renderer/tests": ("renderer_options_tests",),
    "donner/svg/tests": ("svg_document_threading_mode_tests",),
    "donner/svg/tool": ("donner_svg_tool_threads_tests",),
}
