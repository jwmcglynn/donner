"""Generate editor identity with a cache-keyed release commit or a local developer fallback."""

load("@bazel_skylib//rules:common_settings.bzl", "BuildSettingInfo")

def _editor_build_info_impl(ctx):
    commit = ctx.attr._release_commit[BuildSettingInfo].value
    if commit and (len(commit) != 40 or any([c not in "0123456789abcdef" for c in commit.elems()])):
        fail("release_source_commit must be empty or a full lowercase Git SHA")
    inputs = [ctx.file.module, ctx.file.script] if commit else [
        ctx.file.module,
        ctx.file.script,
        ctx.info_file,
    ]
    arguments = [ctx.file.script.path, ctx.file.module.path, ctx.outputs.out.path, commit]
    if not commit:
        arguments.append(ctx.info_file.path)
    ctx.actions.run_shell(
        inputs = inputs,
        outputs = [ctx.outputs.out],
        arguments = arguments,
        command = '/bin/bash "$1" "$2" "$3" "$4"' if commit else '/bin/bash "$1" "$2" "$3" "$4" "$5"',
        env = {"PATH": "/usr/bin:/bin"} if commit else {},
        use_default_shell_env = not commit,
        mnemonic = "DonnerEditorBuildInfo",
        progress_message = "Writing release editor build identity" if commit else "Executing genrule //donner/editor:editor_build_info_txt",
        execution_requirements = {} if commit else {"local": "1", "no-cache": "1"},
    )
    return [DefaultInfo(files = depset([ctx.outputs.out]))]

donner_editor_build_info = rule(
    implementation = _editor_build_info_impl,
    doc = "Generate version/commit metadata; an explicit release commit is an action-key input.",
    attrs = {
        "module": attr.label(mandatory = True, allow_single_file = True),
        "script": attr.label(mandatory = True, allow_single_file = True),
        "out": attr.output(mandatory = True),
        "_release_commit": attr.label(default = "//build_defs:release_source_commit"),
    },
)
