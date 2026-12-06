"""The three pretranslated roles the iOS 27 image composer consumes (//install reads PretranslatedInfo)."""

PretranslatedInfo = provider(
    doc = "How to produce one role's translated tree from its mounted volume (install/translated.bzl).",
    fields = {
        "role": "os, system_cryptex or app_cryptex",
        "driver": "the translate_tree executable (File)",
        "driver_run": "its FilesToRunProvider, for an action that runs it",
        "tool": "the arm64e CLI (File)",
        "tool_run": "its FilesToRunProvider",
        "apple_trustcaches": "Apple's trust cache IM4Ps, for each translated binary's launch-constraint category",
        "edits": "optional checked byte-edit table (File or None)",
        "splices": "optional native arm64 DSC splice bundle (File or None)",
        "bolt_profile": "optional BOLT call-graph / sample profile for the main dyld cache (File or None)",
        "opt_kb": "optional a64opt out-of-place function cloning budget in KiB (int)",
        "runfiles": "runfiles the driver and tool need",
    },
)

def _pretranslate_role_impl(ctx):
    extra = [f for f in (ctx.file.edits, ctx.file.splices, ctx.file.bolt_profile) if f]
    runfiles = ctx.runfiles(files = ctx.files.apple_trustcaches + extra)
    runfiles = runfiles.merge(ctx.attr.driver[DefaultInfo].default_runfiles)
    runfiles = runfiles.merge(ctx.attr.tool[DefaultInfo].default_runfiles)
    return [
        DefaultInfo(files = depset([ctx.executable.driver, ctx.executable.tool]), runfiles = runfiles),
        PretranslatedInfo(
            role = ctx.attr.role,
            driver = ctx.executable.driver,
            driver_run = ctx.attr.driver[DefaultInfo].files_to_run,
            tool = ctx.executable.tool,
            tool_run = ctx.attr.tool[DefaultInfo].files_to_run,
            apple_trustcaches = ctx.files.apple_trustcaches,
            edits = ctx.file.edits,
            splices = ctx.file.splices,
            bolt_profile = ctx.file.bolt_profile,
            opt_kb = ctx.attr.opt_kb,
            runfiles = runfiles,
        ),
    ]

pretranslate_role = rule(
    implementation = _pretranslate_role_impl,
    doc = "The driver, the translator and Apple's trust caches for one role (//install:delta_<role> runs them).",
    attrs = {
        "role": attr.string(mandatory = True, values = ["os", "system_cryptex", "app_cryptex"]),
        "driver": attr.label(mandatory = True, executable = True, cfg = "exec"),
        "tool": attr.label(mandatory = True, executable = True, cfg = "exec"),
        "apple_trustcaches": attr.label_list(allow_files = True),
        "edits": attr.label(allow_single_file = True),
        "splices": attr.label(allow_single_file = True),
        "bolt_profile": attr.label(allow_single_file = True),
        "opt_kb": attr.int(default = 0),
    },
)
