"""Hermetic Metal shader compilation and Objective-C++ unit helpers for compute_offload."""

def _amx_metallib_impl(ctx):
    metallib = ctx.actions.declare_file(ctx.attr.out_metallib)
    header = ctx.actions.declare_file(ctx.attr.out_header)
    sdk = ctx.attr.sdk
    target_flags = ctx.attr.metal_flags
    cmd = """
set -euo pipefail
export DEVELOPER_DIR="$(/usr/bin/sed -n 's/^DEVELOPER_DIR=//p' "$1")"
work="$(/usr/bin/mktemp -d)"
trap 'rm -rf "$work"' EXIT
export HOME="$work" TMPDIR="$work"
/usr/bin/xcrun -sdk {sdk} metal {flags} -c "$2" -o "$work/kernels.air"
/usr/bin/xcrun -sdk {sdk} metallib "$work/kernels.air" -o "$3"
{{
  echo "// Generated from $2 for {sdk}; do not edit."
  echo "#pragma once"
  echo "static const unsigned char kSwitchAmxMetallib[] = {{"
  /usr/bin/xxd -i < "$3"
  echo "}};"
}} > "$4"
""".format(sdk = sdk, flags = " ".join(target_flags))
    ctx.actions.run_shell(
        command = cmd,
        arguments = [ctx.file._xcode_env.path, ctx.file.src.path, metallib.path, header.path],
        inputs = [ctx.file.src, ctx.file._xcode_env, ctx.file._xcode_identity],
        outputs = [metallib, header],
        mnemonic = "AmxMetalCompile",
        progress_message = "Compiling {} Metal library ({})".format(ctx.file.src.basename, sdk),
        execution_requirements = {"requires-darwin": ""},
    )
    return [
        DefaultInfo(files = depset([metallib, header])),
        OutputGroupInfo(
            metallib = depset([metallib]),
            header = depset([header]),
        ),
    ]

amx_metallib = rule(
    implementation = _amx_metallib_impl,
    doc = "Compile a .metal file hermetically to .metallib and an embedded C header.",
    attrs = {
        "src": attr.label(mandatory = True, allow_single_file = [".metal"]),
        "sdk": attr.string(mandatory = True),
        "metal_flags": attr.string_list(),
        "out_metallib": attr.string(mandatory = True),
        "out_header": attr.string(mandatory = True),
        "_xcode_env": attr.label(default = "@xcode//:xcode.env", allow_single_file = True),
        "_xcode_identity": attr.label(default = "@xcode//:identity", allow_single_file = True),
    },
)

def _objcxx_units_impl(ctx):
    units = []
    for src in ctx.files.srcs:
        unit = ctx.actions.declare_file("{}/{}.cpp".format(ctx.label.name, src.basename))
        ctx.actions.write(unit, '#include "{}"\n'.format(src.path))
        units.append(unit)
    return [DefaultInfo(files = depset(units))]

amx_objcxx_units = rule(
    implementation = _objcxx_units_impl,
    doc = "Wrap .mm sources in generated .cpp files for cc_library/cc_test with -x objective-c++.",
    attrs = {"srcs": attr.label_list(allow_files = [".mm"], mandatory = True)},
)
