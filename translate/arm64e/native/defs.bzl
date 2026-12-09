"""Hermetic, profile-independent Cortex-A57 native DSC splice rules (//translate/arm64e/native)."""

load("@xcode//:defs.bzl", "DEVELOPER_DIR", "IPHONEOS_SDK", "XCODE_TOOLCHAIN")
load("//bazel/testing:defs.bzl", "host_test")

_REQUIREMENTS = {"requires-darwin": ""}

_ENV = {
    "DEVELOPER_DIR": DEVELOPER_DIR,
    "LANG": "C",
    "LC_ALL": "C",
    "PATH": "/usr/bin:/bin:/usr/sbin:/sbin",
    "TZ": "UTC",
    "ZERO_AR_DATE": "1",
}

_COMMON_FLAGS = [
    "-target",
    "arm64-apple-ios17.0",
    "-mcpu=cortex-a57",
    "-isysroot",
    IPHONEOS_SDK,
    "-fno-exceptions",
    "-fno-asynchronous-unwind-tables",
    "-fno-unwind-tables",
    "-fno-stack-protector",
    "-fno-common",
    "-fvisibility=hidden",
    "-Werror=date-time",
    "-ffile-prefix-map=.=.",
    "-fdebug-prefix-map=.=.",
]

def _include_dirs(ctx):
    dirs = []
    seen = {}
    for d in ctx.attr.includes:
        if d not in seen:
            seen[d] = True
            dirs.append(d)
    for h in ctx.files.hdrs:
        if h.dirname not in seen:
            seen[h.dirname] = True
            dirs.append(h.dirname)
    return dirs

def _a64x_dsc_splice_impl(ctx):
    out = ctx.actions.declare_file(ctx.label.name + ".a64xsplice")
    spec = ctx.actions.declare_file(ctx.label.name + ".spec")

    lines = []
    exported_obj_syms = {}
    for row in sorted(ctx.attr.entries):
        lines.append("E " + row)
        parts = row.split(" ")
        if len(parts) == 5:
            exported_obj_syms[parts[4]] = True
    for row in sorted(ctx.attr.imports):
        lines.append("I " + row)
    for row in sorted(ctx.attr.inplace):
        lines.append("P " + row)
    ctx.actions.write(spec, "\n".join(lines) + ("\n" if lines else ""))

    pack_args = ctx.actions.args()
    pack_args.add("pack")
    pack_args.add("--name", ctx.label.name)
    pack_args.add("--spec", spec)
    pack_args.add("--out", out)
    pack_inputs = [spec]

    if ctx.files.srcs or ctx.files.extra_objs:
        inc_flags = []
        for d in _include_dirs(ctx):
            inc_flags.extend(["-I", d])

        objs = list(ctx.files.extra_objs)
        hdr_inputs = ctx.files.hdrs + [ctx.file._xcode_identity]
        for idx, src in enumerate(ctx.files.srcs):
            obj = ctx.actions.declare_file("{}_objs/{}_{}.o".format(ctx.label.name, idx, src.basename))
            is_asm = src.extension in ("s", "S")
            is_cpp = src.extension == "cpp"
            args = ctx.actions.args()
            args.add_all(_COMMON_FLAGS)
            if is_cpp:
                args.add("-fno-rtti")
            if not is_asm:
                args.add("-O3")
                if ctx.attr.lto:
                    args.add("-flto=full")
            args.add_all(inc_flags)
            args.add_all(ctx.attr.copts)
            args.add("-c", src)
            args.add("-o", obj)
            ctx.actions.run(
                executable = XCODE_TOOLCHAIN + ("/clang++" if is_cpp else "/clang"),
                arguments = [args],
                inputs = [src] + hdr_inputs,
                outputs = [obj],
                env = _ENV,
                mnemonic = "A64xSpliceCompile",
                progress_message = "Compiling Cortex-A57 splice object %{input}",
                execution_requirements = _REQUIREMENTS,
            )
            objs.append(obj)

        # An empty Mach-O object forces Apple ld -r to run full LTO codegen and emit a real MH_OBJECT.
        anchor_s = ctx.actions.declare_file(ctx.label.name + "_anchor.s")
        ctx.actions.write(anchor_s, "")
        anchor_o = ctx.actions.declare_file(ctx.label.name + "_anchor.o")
        ctx.actions.run(
            executable = XCODE_TOOLCHAIN + "/clang",
            arguments = ["-target", "arm64-apple-ios17.0", "-mcpu=cortex-a57", "-c", anchor_s.path, "-o", anchor_o.path],
            inputs = [anchor_s, ctx.file._xcode_identity],
            outputs = [anchor_o],
            env = _ENV,
            mnemonic = "A64xSpliceAnchor",
            execution_requirements = _REQUIREMENTS,
        )

        linked = ctx.actions.declare_file(ctx.label.name + ".linked.o")
        ld_args = ctx.actions.args()
        ld_args.add_all(["-r", "-arch", "arm64", "-platform_version", "ios", "17.0", "17.0"])
        for sym in sorted(exported_obj_syms.keys()):
            ld_args.add("-exported_symbol", sym)
        ld_args.add("-o", linked)
        ld_args.add_all(objs)
        ld_args.add(anchor_o)
        ctx.actions.run(
            executable = XCODE_TOOLCHAIN + "/ld",
            arguments = [ld_args],
            inputs = objs + [anchor_o, ctx.file._xcode_identity],
            outputs = [linked],
            env = _ENV,
            mnemonic = "A64xSpliceLink",
            progress_message = "Linking Cortex-A57 splice unit %{label}",
            execution_requirements = _REQUIREMENTS,
        )
        pack_args.add("--obj", linked)
        pack_inputs.append(linked)

    ctx.actions.run(
        executable = ctx.executable._packer,
        arguments = [pack_args],
        inputs = pack_inputs,
        outputs = [out],
        mnemonic = "A64xSplicePack",
        progress_message = "Verifying and packing Cortex-A57 splice unit %{label}",
    )
    return [DefaultInfo(files = depset([out]))]

a64x_dsc_splice = rule(
    implementation = _a64x_dsc_splice_impl,
    doc = "Compile, verify (ARMv8.0-only, 0 writable globals, 0 undeclared imports) and pack one DSC splice unit.",
    attrs = {
        "srcs": attr.label_list(allow_files = [".c", ".cpp", ".s", ".S"]),
        "extra_objs": attr.label_list(allow_files = [".o"]),
        "hdrs": attr.label_list(allow_files = True),
        "includes": attr.string_list(),
        "copts": attr.string_list(),
        "lto": attr.bool(default = True),
        "entries": attr.string_list(doc = "<dylib> <dsc_sym_or_-> <va_hex> <stock_hex> <obj_sym>"),
        "imports": attr.string_list(doc = "<obj_sym> <dylib> <dsc_sym_or_-> <va_hex> <stock_hex> <addend_dec>"),
        "inplace": attr.string_list(doc = "<dylib> <dsc_sym_or_-> <va_hex> <off_hex> <stock_csv> <patch_csv>"),
        "_packer": attr.label(default = "//translate/arm64e/native:splice_pack", executable = True, cfg = "exec"),
        "_xcode_identity": attr.label(default = "@xcode//:identity", allow_single_file = True),
    },
)

def _a64x_dsc_splice_bundle_impl(ctx):
    out = ctx.actions.declare_file(ctx.label.name + ".a64xsplice")
    args = ctx.actions.args()
    args.add_all(["merge", "--out", out])
    args.add_all(ctx.files.units)
    ctx.actions.run(
        executable = ctx.executable._packer,
        arguments = [args],
        inputs = ctx.files.units,
        outputs = [out],
        mnemonic = "A64xSpliceMerge",
        progress_message = "Merging Cortex-A57 splice bundle %{label}",
    )
    return [DefaultInfo(files = depset([out]))]

a64x_dsc_splice_bundle = rule(
    implementation = _a64x_dsc_splice_bundle_impl,
    doc = "Deterministically merge per-library .a64xsplice units into one bundle.",
    attrs = {
        "units": attr.label_list(mandatory = True, allow_files = [".a64xsplice"]),
        "_packer": attr.label(default = "//translate/arm64e/native:splice_pack", executable = True, cfg = "exec"),
    },
)

ARM_MATH_BASE_HDRS = [
    "@arm_optimized_routines//:math/include/mathlib.h",
    "@arm_optimized_routines//:math/include/test_defs.h",
    "@arm_optimized_routines//:math/include/test_sig.h",
    "@arm_optimized_routines//:math/math_config.h",
    "@arm_optimized_routines//:math/poly_generic.h",
    "@arm_optimized_routines//:math/poly_scalar_f32.h",
    "@arm_optimized_routines//:math/poly_scalar_f64.h",
    "@arm_optimized_routines//:math/pow_common.h",
    "@arm_optimized_routines//:math/powf_common.h",
    "@arm_optimized_routines//:math/sincosf.h",
]

def a64x_sym_entries(dylib, items, default_stock = "d503237f"):
    """Build splice entry specs for named symbols in one dylib.

    Each item is either:
      - "sym" -> "<dylib> sym 0 <default_stock> sym"
      - ("sym", "stock") -> "<dylib> sym 0 stock sym"
      - ("sym", "stock", "obj_sym") -> "<dylib> sym 0 stock obj_sym"
    """
    out = []
    for item in items:
        if type(item) == "string":
            out.append("{} {} 0 {} {}".format(dylib, item, default_stock, item))
        elif len(item) == 2:
            out.append("{} {} 0 {} {}".format(dylib, item[0], item[1], item[0]))
        else:
            out.append("{} {} 0 {} {}".format(dylib, item[0], item[1], item[2]))
    return out

def a64x_splice_host_test(name, srcs, data = [], copts = [], deps = [], **kwargs):
    """Host test for a DSC splice unit or bundle using the shared JIT harness."""
    base_deps = [
        "//translate/arm64e/native:splice_test_harness",
        "//translate/arm64e/test:a64x",
        "//translate/arm64e/test:macho",
    ]
    all_deps = list(base_deps)
    for d in deps:
        if d not in all_deps:
            all_deps.append(d)
    all_copts = ["-fno-sanitize=function"] + [c for c in copts if c != "-fno-sanitize=function"]
    host_test(
        name = name,
        srcs = srcs,
        copts = all_copts,
        data = data,
        deps = all_deps,
        **kwargs
    )
