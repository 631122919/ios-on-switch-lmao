"""Build a Cortex-R4 bootstrap in its bounded persistent firmware island, and the ELF images its CPU tests run."""

load("@rules_python//python:py_test.bzl", "py_test")

_TOOLCHAIN_ATTRS = {
    "_gcc": attr.label(default = "@arm_none_eabi//:bin/arm-none-eabi-gcc", executable = True, allow_single_file = True, cfg = "exec"),
    "_objcopy": attr.label(default = "@arm_none_eabi//:bin/arm-none-eabi-objcopy", executable = True, allow_single_file = True, cfg = "exec"),
    "_toolchain": attr.label(default = "@arm_none_eabi//:all"),
}

A3_FIRMWARE = "//drivers/SwitchWLAN:firmware/brcm/brcmfmac4356A3-pcie.bin"

A3_TEST_COPTS = [
    "-mcpu=cortex-r4",
    "-mthumb",
    "-mno-unaligned-access",
    "-Os",
    "-Wall",
    "-Wextra",
    "-Werror",
    "-ffreestanding",
    "-fno-builtin",
    "-nostdlib",
]

_LINK_COPTS = [
    "-mcpu=cortex-r4",
    "-mthumb",
    "-mno-unaligned-access",
    "-Os",
    "-ffreestanding",
    "-fno-builtin",
    "-nostdlib",
]

_ASM_LINK_COPTS = [
    "-mcpu=cortex-r4",
    "-mthumb",
    "-nostdlib",
]

_CPU_TEST_DEPS = [
    "//drivers/SwitchWLAN/firmware/tools:a3_cpu_harness",
    "//drivers/SwitchWLAN/firmware/tools:arm_tools",
]

_LTO = (
    ("", []),
    ("_lto", ["-flto"]),
)

def _link(ctx, elf, flags, srcs, inputs):
    args = ctx.actions.args()
    args.add_all(flags)
    args.add_all(srcs)
    args.add("-o", elf)
    ctx.actions.run(
        executable = ctx.executable._gcc,
        arguments = [args],
        inputs = inputs,
        tools = ctx.files._toolchain,
        outputs = [elf],
        mnemonic = "WlanA3Link",
        env = {"PATH": "/usr/bin:/bin"},
    )

def _payload_impl(ctx):
    elf = ctx.actions.declare_file(ctx.label.name + ".elf")
    flags = [
        "-mcpu=cortex-r4",
        "-mthumb",
        "-mfloat-abi=soft",
        "-mno-unaligned-access",
        "-Os",
        "-ffreestanding",
        "-fno-builtin",
        "-fno-stack-protector",
        "-fno-unwind-tables",
        "-fno-asynchronous-unwind-tables",
        "-ffunction-sections",
        "-fdata-sections",
        "-nostdlib",
        "-Wall",
        "-Wextra",
        "-Werror",
        "-Wl,--build-id=none,--gc-sections,--fatal-warnings,--no-warn-rwx-segments",
    ]
    flags.append("-DDEVELOPMENT=" + ("1" if ctx.attr.development else "0"))
    if ctx.attr.lto:
        flags.extend([
            "-flto",
            "-flto-partition=one",
        ])
    if ctx.attr.candidate:
        flags.append("-DSWITCH_A3_CANDIDATE=1")
        flags.append("-DSWITCH_A3_INIT_RECLAIM=1")
        flags.append("-DSWITCH_A3_SECURITY=1")
        flags.append("-DSWITCH_A3_FULLMAC_AWDL=1")
        flags.append("-DSWITCH_A3_ROM_LIBC=1")
        flags.extend([
            "-fipa-pta",
            "-fmerge-all-constants",
            "-fno-caller-saves",
            "-fno-schedule-insns2",
            "-fno-optimize-sibling-calls",
            "-fno-ipa-bit-cp",
            "-fno-tree-vrp",
            "-fno-tree-tail-merge",
            "-fno-tree-dominator-opts",
            "-fno-if-conversion",
            "-fno-move-loop-invariants",
            "-fno-reorder-blocks",
            "-fno-bit-tests",
            "-fno-lra-remat",
            "-fno-inline-small-functions",
        ])
    flags.extend(["-Wl,--undefined=" + symbol for symbol in ctx.attr.retain_symbols])
    flags.extend(["-T", ctx.file.link_script.path])
    _link(ctx, elf, flags, ctx.files.srcs, ctx.files.srcs + ctx.files.hdrs + [ctx.file.link_script])
    binary = ctx.actions.declare_file(ctx.label.name + ".bin")
    ctx.actions.run(
        executable = ctx.executable._objcopy,
        arguments = ["-O", "binary", elf.path, binary.path],
        inputs = [elf],
        tools = ctx.files._toolchain,
        outputs = [binary],
        mnemonic = "WlanA3Objcopy",
    )
    header = ctx.outputs.header
    ctx.actions.run(
        executable = ctx.executable._header,
        arguments = [elf.path, binary.path, header.path] + (["--candidate"] if ctx.attr.candidate else []),
        inputs = [elf, binary],
        outputs = [header],
        mnemonic = "WlanA3Header",
    )
    return [
        DefaultInfo(files = depset([header])),
        OutputGroupInfo(elf = depset([elf]), binary = depset([binary])),
    ]

switch_wlan_a3_payload = rule(
    implementation = _payload_impl,
    attrs = _TOOLCHAIN_ATTRS | {
        "srcs": attr.label_list(allow_files = [".c", ".S"], mandatory = True),
        "hdrs": attr.label_list(allow_files = [".h"]),
        "link_script": attr.label(allow_single_file = True, mandatory = True),
        "header": attr.output(mandatory = True),
        "development": attr.bool(default = False),
        "retain_symbols": attr.string_list(),
        "lto": attr.bool(default = False),
        "candidate": attr.bool(default = False),
        "_header": attr.label(default = ":payload_header", executable = True, cfg = "exec"),
    },
)

def _test_image_impl(ctx):
    elf = ctx.actions.declare_file(ctx.label.name + ".elf")
    flags = ctx.attr.copts + ["-Wa,-I" + file.dirname for file in ctx.files.incbin]
    _link(ctx, elf, flags, ctx.files.srcs, ctx.files.srcs + ctx.files.hdrs + ctx.files.incbin)
    return [DefaultInfo(files = depset([elf]))]

switch_wlan_a3_test_image = rule(
    implementation = _test_image_impl,
    doc = "One gcc compile and link of a CPU test's sources, in srcs order, into <name>.elf.",
    attrs = _TOOLCHAIN_ATTRS | {
        "srcs": attr.label_list(allow_files = [".c", ".S"], mandatory = True),
        "hdrs": attr.label_list(allow_files = [".h"]),
        "copts": attr.string_list(mandatory = True),
        "incbin": attr.label_list(allow_files = True, doc = "Files the assembler's .incbin reads, found through -Wa,-I."),
    },
)

def switch_wlan_a3_payload_pair(name, srcs, hdrs, link_script, header_base, **kwargs):
    switch_wlan_a3_payload(
        name = name,
        srcs = srcs,
        hdrs = hdrs,
        development = True,
        header = header_base + ".h",
        link_script = link_script,
        **kwargs
    )
    switch_wlan_a3_payload(
        name = name + "_release",
        srcs = srcs,
        hdrs = hdrs,
        header = header_base + "_release.h",
        link_script = link_script,
        **kwargs
    )
    for group in ("elf", "binary"):
        native.filegroup(
            name = "%s_%s" % (name, group),
            srcs = [
                ":" + name,
                ":%s_release" % name,
            ],
            output_group = group,
        )

def switch_wlan_a3_link_image(name, srcs, hdrs, entry, asm = False, extra_copts = []):
    base = _ASM_LINK_COPTS if asm else _LINK_COPTS
    switch_wlan_a3_test_image(
        name = name,
        srcs = srcs,
        hdrs = hdrs,
        copts = base + extra_copts + ["-Wl,-Ttext=0x20e900,--entry=%s,--build-id=none" % entry],
    )

def switch_wlan_a3_cpu_test(name, srcs, data, deps = [], env = None, main = None):
    kwargs = {}
    if env != None:
        kwargs["env"] = env
    if main != None:
        kwargs["main"] = main
    py_test(
        name = name,
        srcs = srcs,
        data = data,
        tags = ["no-sandbox"],
        deps = _CPU_TEST_DEPS + deps,
        **kwargs
    )

def switch_wlan_a3_lto_images(name, srcs, hdrs, entry, extra_copts = [], text = "0x10000", gc_sections = False, incbin = []):
    link_flags = "-Wl,-Ttext=%s,--entry=%s,--build-id=none%s" % (
        text,
        entry,
        ",--gc-sections" if gc_sections else "",
    )
    for suffix, lto in _LTO:
        switch_wlan_a3_test_image(
            name = name + suffix,
            srcs = srcs,
            hdrs = hdrs,
            copts = A3_TEST_COPTS + lto + extra_copts + [link_flags],
            incbin = incbin,
        )

def switch_wlan_a3_lto_cpu_test(
        name,
        srcs,
        hdrs,
        entry,
        extra_copts = [],
        gc_sections = False,
        incbin = [],
        extra_data = [],
        variants = None):
    data = []
    if variants:
        for suffix, variant_copts in variants:
            image = name + suffix
            switch_wlan_a3_lto_images(
                name = image,
                srcs = srcs,
                hdrs = hdrs,
                entry = entry,
                extra_copts = extra_copts + variant_copts,
                gc_sections = gc_sections,
                incbin = incbin,
            )
            data.extend([":" + image, ":" + image + "_lto"])
    else:
        switch_wlan_a3_lto_images(
            name = name,
            srcs = srcs,
            hdrs = hdrs,
            entry = entry,
            extra_copts = extra_copts,
            gc_sections = gc_sections,
            incbin = incbin,
        )
        data.extend([":" + name, ":" + name + "_lto"])
    switch_wlan_a3_cpu_test(
        name = name + "_test",
        srcs = [name + "_test.py"],
        data = data + extra_data,
    )

def switch_wlan_a3_control_cpu_test(
        name,
        srcs,
        hdrs,
        cases,
        timeout = None,
        link_copts = [],
        lto = False,
        custom_py = None,
        extra_data = []):
    images = [name]
    if lto:
        images.append(name.replace("_cpu", "_lto_cpu"))
    data = []
    for image in images:
        extra = (["-flto"] if "_lto" in image else []) + link_copts
        for development in (0, 1):
            target = "%s_dev%d" % (image, development)
            switch_wlan_a3_test_image(
                name = target,
                srcs = srcs + ["control_test_start.S"],
                hdrs = hdrs,
                copts = A3_TEST_COPTS + [
                    "-std=c11",
                    "-DDEVELOPMENT=%d" % development,
                    "-Wl,-Ttext=0x10000,--entry=switch_control_test_start,--build-id=none",
                ] + extra,
            )
            data.append(":" + target)
    if custom_py != None:
        switch_wlan_a3_cpu_test(
            name = name + "_test",
            srcs = [
                "control_cpu_test.py",
                custom_py,
            ],
            data = data + extra_data,
        )
    else:
        env = {
            "SWITCH_A3_IMAGES": ",".join(images),
            "SWITCH_A3_CASES": str(cases),
        }
        if timeout != None:
            env["SWITCH_A3_TIMEOUT"] = str(timeout)
        switch_wlan_a3_cpu_test(
            name = name + "_test",
            srcs = ["control_cpu_test.py"],
            main = "control_cpu_test.py",
            data = data + extra_data,
            env = env,
        )
