"""Filter a filegroup's files by extension for ios_binary source/header lists."""

def _filter_files_impl(ctx):
    out = [
        f
        for f in ctx.files.srcs
        if f.extension in ctx.attr.extensions and not any([f.basename.endswith(s) for s in ctx.attr.exclude_suffixes])
    ]
    return [DefaultInfo(files = depset(out))]

filter_files = rule(
    implementation = _filter_files_impl,
    attrs = {
        "srcs": attr.label_list(allow_files = True, mandatory = True),
        "extensions": attr.string_list(mandatory = True),
        "exclude_suffixes": attr.string_list(default = []),
    },
)
