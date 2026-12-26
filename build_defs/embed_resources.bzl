"""
Embed resource files into a C++ source file.
"""

load("@rules_cc//cc:defs.bzl", "cc_library")

def _sanitize_filename(filename):
    """Returns a sanitized version of the given filename.

    This is used to generate C++ output filenames from resource labels.
    """
    return "".join(
        [ch if ch.isalnum() else "_" for ch in filename.elems()],
    )

def _embed_resources_generate_header_impl(ctx):
    """Run `//tools:embed_resources` to generate the C++ header and byte-array source files.

    Generates a C++ header file that declares extern symbols for embedded resources and provides
    `const std::span<const unsigned char>` accessors in the `donner::embedded` namespace, together
    with one `.cpp` byte-array source file per input resource.
    """
    variable_names = ctx.attr.variable_names
    srcs = ctx.attr.srcs
    cpp_outs = ctx.outputs.cpp_outs

    if len(variable_names) != len(srcs) or len(variable_names) != len(cpp_outs):
        fail("Mismatched variable_names ({}), srcs ({}), and cpp_outs ({})".format(
            len(variable_names),
            len(srcs),
            len(cpp_outs),
        ))

    input_files = []
    resource_specs = []
    args = ctx.actions.args()
    args.add("--header", ctx.outputs.out.path)

    for variable_name, src_target, cpp_out in zip(variable_names, srcs, cpp_outs):
        target_files = src_target.files.to_list()
        if len(target_files) != 1:
            fail("Expected a single file for resource '{}', got {} files from {}".format(
                variable_name,
                len(target_files),
                src_target.label,
            ))
        src_file = target_files[0]
        input_files.append(src_file)
        args.add("--cpp-out", cpp_out.path)
        resource_specs.append("{}={}".format(variable_name, src_file.path))

    args.add_all(resource_specs)

    ctx.actions.run(
        inputs = input_files,
        outputs = [ctx.outputs.out] + cpp_outs,
        executable = ctx.executable._embed_resources,
        arguments = [args],
        mnemonic = "EmbedResources",
    )

    return [DefaultInfo(files = depset(cpp_outs))]

embed_resources_generate_header = rule(
    implementation = _embed_resources_generate_header_impl,
    attrs = {
        "srcs": attr.label_list(
            mandatory = True,
            allow_files = True,
            doc = "Resource files to embed, in variable_names order.",
        ),
        "variable_names": attr.string_list(
            mandatory = True,
            doc = "Names of variables to expose.",
        ),
        "out": attr.output(
            mandatory = True,
            doc = "Header file to generate.",
        ),
        "cpp_outs": attr.output_list(
            allow_empty = False,
            mandatory = True,
            doc = "Generated C++ byte-array source files, in variable_names order.",
        ),
        "_embed_resources": attr.label(
            executable = True,
            default = "//tools:embed_resources",
            cfg = "exec",
        ),
    },
)

def _save_repro_dict_impl(ctx):
    """Implementation for rule that outputs the header_output and resources parameters as JSON."""
    repro_json = {
        "header_output": ctx.attr.header_output,
        "resources": ctx.attr.resources,
    }

    ctx.actions.write(
        output = ctx.outputs.out,
        content = json.encode(repro_json),
    )

_save_repro_dict = rule(
    implementation = _save_repro_dict_impl,
    attrs = {
        "resources": attr.string_dict(
            mandatory = True,
            doc = "Dict mapping each resource file to its variable name.",
        ),
        "header_output": attr.string(
            mandatory = True,
            doc = "Path to the header file that will be generated.",
        ),
        "out": attr.output(mandatory = True, doc = "JSON file to generate with resource mapping."),
    },
)

def embed_resources(name, resources, header_output, **kwargs):
    """Embed resources into C++ source files.

    This rule will generate a C++ source file for each input file, and a header file that declares
    the extern data symbols and exposes a `const std::span<const unsigned char>` named
    `donner::embedded::<variable_name>`.
    Args:
        name: The name of the generated target.
        resources: Dict mapping each C++ variable name to the asset file to embed,
            e.g. `{variable_name: src_file}`.
        header_output: Path (relative to the package) of the header to generate.
            The header may be included with `#include "<header_output>"`, and declares a
            `const std::span<const unsigned char>` named `donner::embedded::<variable_name>`.
        **kwargs: Additional keyword arguments passed to cc_library.
    """
    sorted_items = sorted(resources.items())
    variable_names = [vn for vn, _ in sorted_items]
    srcs = [src for _, src in sorted_items]
    cpp_outs = [_sanitize_filename(src) + ".cpp" for _, src in sorted_items]

    _save_repro_dict(
        name = name + "_repro_json",
        header_output = header_output,
        resources = resources,
        out = name + "_repro.json",
        tags = ["embed_resources_repro"],
    )

    header_output_name = header_output.split("/")[-1]
    header_output_dir = "/".join(header_output.split("/")[:-1])

    embed_resources_generate_header(
        name = name + "_header_gen",
        srcs = srcs,
        variable_names = variable_names,
        out = header_output_name,
        cpp_outs = cpp_outs,
        testonly = kwargs.get("testonly", False),
        visibility = kwargs.get("visibility"),
        # Propagate incompatibility so wildcard builds skip resource generation
        # when the sources come from repos that are not fetched (e.g. dev-only
        # http_file repos hidden from BCR consumers).
        target_compatible_with = kwargs.get("target_compatible_with"),
    )

    cc_library(
        name = name,
        srcs = [":" + name + "_header_gen"],
        hdrs = [header_output_name],
        include_prefix = header_output_dir,
        **kwargs
    )
