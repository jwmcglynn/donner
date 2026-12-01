"""Donner module extension for build-time feature configuration.

Usage in a downstream project's MODULE.bazel:

    donner = use_extension("@donner//config:extensions.bzl", "donner")
    donner.configure(
        renderer = "tiny_skia",
        text = True,
        text_full = True,
    )
    use_repo(donner, "donner_config")

All options have built-in defaults, so calling donner.configure() with no
arguments (or not calling it at all) produces the same result as the
hardcoded defaults.

Renderers:
  - renderer="tiny_skia": Software rasterizer (default).
  - renderer="geode":     GPU renderer (native Metal on macOS, Vulkan on Linux). Also enables
                          the Geode build targets, including
                          //donner/svg/renderer:geode_surface_renderer for presenting to an
                          application's Metal layer on macOS, or to a canvas in WebAssembly
                          builds with the browser backend.
  - renderer="skia":      Legacy value kept for compatibility; selects tiny_skia.

Text rendering tiers:
  - text=False:              No text rendering.
  - text=True:               Simple text (stb_truetype only — TTF/OTF, kern-table kerning).
  - text=True, text_full=True: Full text (FreeType hinted outlines, HarfBuzz GSUB/GPOS, WOFF2).

Threading:
  - threading=True:  The task scheduler runs work on worker threads (default).
  - threading=False: Threading is compiled out: every task runs inline on its calling thread and
                     no thread is started. Same as --@donner//donner/base:threading=false.
                     Incompatible with renderer="geode" (Geode always builds with threads).
"""

_DEFAULTS = dict(
    renderer = "tiny_skia",
    filters = True,
    text = True,
    text_full = False,
    threading = True,
)

_configure = tag_class(attrs = {
    "renderer": attr.string(
        default = _DEFAULTS["renderer"],
        values = ["geode", "skia", "tiny_skia"],
    ),
    "filters": attr.bool(default = _DEFAULTS["filters"]),
    "text": attr.bool(default = _DEFAULTS["text"]),
    "text_full": attr.bool(default = _DEFAULTS["text_full"]),
    "threading": attr.bool(default = _DEFAULTS["threading"]),
})

def _donner_config_repo_impl(rctx):
    rctx.file("BUILD.bazel", 'exports_files(["config.bzl"])\n')
    rctx.file("config.bzl", """\
DONNER_CONFIG = {{
    "renderer": {renderer},
    "filters": {filters},
    "text": {text},
    "text_full": {text_full},
    "threading": {threading},
}}
""".format(
        renderer = repr(rctx.attr.renderer),
        filters = repr(rctx.attr.filters),
        text = repr(rctx.attr.text),
        text_full = repr(rctx.attr.text_full),
        threading = repr(rctx.attr.threading),
    ))

_donner_config_repo = repository_rule(
    implementation = _donner_config_repo_impl,
    attrs = {
        "renderer": attr.string(default = _DEFAULTS["renderer"]),
        "filters": attr.bool(default = _DEFAULTS["filters"]),
        "text": attr.bool(default = _DEFAULTS["text"]),
        "text_full": attr.bool(default = _DEFAULTS["text_full"]),
        "threading": attr.bool(default = _DEFAULTS["threading"]),
    },
)

def _donner_impl(module_ctx):
    cfg = dict(**_DEFAULTS)

    for mod in module_ctx.modules:
        for tag in mod.tags.configure:
            if mod.is_root:
                cfg = dict(
                    renderer = tag.renderer,
                    filters = tag.filters,
                    text = tag.text,
                    text_full = tag.text_full,
                    threading = tag.threading,
                )

    if cfg["renderer"] == "geode" and not cfg["threading"]:
        fail('donner.configure: renderer="geode" requires threading = True (Geode always builds with threads)')

    _donner_config_repo(name = "donner_config", **cfg)

donner = module_extension(
    implementation = _donner_impl,
    tag_classes = {"configure": _configure},
)
