"""Hermetic, Bazel-cached ARM64e -> LLVM IR -> Cortex-A57 lifting rules."""

load("//translate/arm64e/native:defs.bzl", "a64x_dsc_splice", "a64x_dsc_splice_bundle")

_ENV = {
    "LANG": "C",
    "LC_ALL": "C",
    "TZ": "UTC",
}

def _a64x_llvm_lift_impl(ctx):
    spec = ctx.file.spec
    base = ctx.label.name
    ll = ctx.actions.declare_file(base + ".ll")
    opt_bc = ctx.actions.declare_file(base + ".opt.bc")
    obj = ctx.actions.declare_file(base + ".o")

    ctx.actions.run(
        executable = ctx.executable._lifter,
        arguments = ["--spec", spec.path, "--out", ll.path],
        inputs = [spec],
        outputs = [ll],
        env = _ENV,
        mnemonic = "A64LiftIR",
        progress_message = "Lifting ARM64e function %{input} to LLVM IR",
    )

    ctx.actions.run(
        executable = ctx.executable._opt,
        arguments = [
            "-passes=default<O3>",
            "-mcpu=cortex-a57",
            "-mattr=-lse,-fullfp16,-pauth",
            ll.path,
            "-o",
            opt_bc.path,
        ],
        inputs = [ll],
        outputs = [opt_bc],
        env = _ENV,
        mnemonic = "A64LiftOpt",
        progress_message = "Optimizing lifted LLVM IR %{input} (-O3 cortex-a57)",
    )

    ctx.actions.run(
        executable = ctx.executable._llc,
        arguments = [
            "-mtriple=arm64-apple-ios17.0",
            "-mcpu=cortex-a57",
            "-mattr=-lse,-fullfp16,-pauth",
            "-O3",
            "-filetype=obj",
            opt_bc.path,
            "-o",
            obj.path,
        ],
        inputs = [opt_bc],
        outputs = [obj],
        env = _ENV,
        mnemonic = "A64LiftCodegen",
        progress_message = "Compiling lifted IR %{input} to Cortex-A57 object",
    )

    return [
        DefaultInfo(files = depset([obj])),
        OutputGroupInfo(
            ll = depset([ll]),
            opt_bc = depset([opt_bc]),
            obj = depset([obj]),
        ),
    ]

a64x_llvm_lift = rule(
    implementation = _a64x_llvm_lift_impl,
    doc = "Lift one pinned ARM64e function spec to SSA LLVM IR, optimize with opt -O3, and emit a Cortex-A57 Mach-O .o.",
    attrs = {
        "spec": attr.label(mandatory = True, allow_single_file = [".lift"]),
        "_lifter": attr.label(default = "//translate/arm64e/lift:a64lift", executable = True, cfg = "exec"),
        "_opt": attr.label(default = "@llvm//:bin/opt", allow_single_file = True, executable = True, cfg = "exec"),
        "_llc": attr.label(default = "@llvm//:bin/llc", allow_single_file = True, executable = True, cfg = "exec"),
    },
)

def a64x_llvm_lift_unit(name, functions):
    """Lift a group of same-region functions into one a64x_dsc_splice unit.

    Args:
        name: Splice unit name.
        functions: List of dicts with keys: name, spec, dylib, va, stock_word, obj_sym.
    """
    objs = []
    entries = []
    for fn in functions:
        lift_name = name + "_" + fn["name"]
        a64x_llvm_lift(
            name = lift_name,
            spec = fn["spec"],
        )
        objs.append(":" + lift_name)
        entries.append("{} - {} {} {}".format(
            fn["dylib"],
            fn["va"],
            fn["stock_word"],
            fn["obj_sym"],
        ))

    a64x_dsc_splice(
        name = name,
        extra_objs = objs,
        entries = entries,
    )

def a64x_llvm_lift_bundle(name, unit_groups):
    """Build per-framework lifted splice units and merge them into one .a64xsplice bundle.

    Args:
        name: Output bundle target name.
        unit_groups: Dict mapping unit_name -> list of function descriptors.
    """
    unit_labels = []
    for unit_name in sorted(unit_groups.keys()):
        a64x_llvm_lift_unit(
            name = unit_name,
            functions = unit_groups[unit_name],
        )
        unit_labels.append(":" + unit_name)

    a64x_dsc_splice_bundle(
        name = name,
        units = unit_labels,
    )
