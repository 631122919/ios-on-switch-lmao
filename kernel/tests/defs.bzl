"""Shared Starlark macros and path helpers for //kernel/tests."""

load("@bazel_skylib//rules:copy_file.bzl", "copy_file")
load("//bazel/testing:defs.bzl", "host_library", "host_test")

XNU_17 = "10063.141.1"
XNU_27 = "12377.121.6"
XNU_TREES = (("17", XNU_17), ("27", XNU_27))
XNU_VERSIONS = (("10063", XNU_17), ("12377", XNU_27))

STRICT_C11_COPTS = [
    "-std=c11",
    "-Wconversion",
    "-Wsign-conversion",
]

def xnu_17(*paths):
    """Labels under //kernel/xnu-10063.141.1/<path>."""
    return ["//kernel/xnu-{}/{}".format(XNU_17, p) for p in paths]

def xnu_27(*paths):
    """Labels under //kernel/xnu-12377.121.6/<path>."""
    return ["//kernel/xnu-{}/{}".format(XNU_27, p) for p in paths]

def xnu_both(*paths):
    """Labels under both XNU trees for each <component>:<relpath>."""
    return xnu_17(*paths) + xnu_27(*paths)

def switch_files(*paths):
    """Labels under //kernel/switch:<path>."""
    return ["//kernel/switch:" + p for p in paths]

def _hdr_rule_name(out):
    return "_hdr_" + out.replace("/", "_").replace(".", "_")

def copy_switch_header(spec, name = None):
    """Copy a header into this package once and return its local output path.

    spec is either:
      - "switch/<name>.h" (copies //kernel/switch:include/switch/<name>.h -> switch/<name>.h)
      - "<dir>/<name>.h" (copies //kernel/switch:<dir>/<name>.h -> <dir>/<name>.h)
      - (src_label, out_path) for any explicit source label and destination path.
    """
    if type(spec) == "tuple":
        src, out = spec
    else:
        out = spec
        if out.startswith("switch/"):
            src = "//kernel/switch:include/" + out
        else:
            src = "//kernel/switch:" + out
    rule_name = name or _hdr_rule_name(out)
    if not native.existing_rule(rule_name):
        copy_file(
            name = rule_name,
            src = src,
            out = out,
        )
    return out

def copy_switch_headers(specs):
    """Copy a list of header specs once each and return their local output paths."""
    return [copy_switch_header(s) for s in specs]

def xnu_test(
        name,
        srcs = None,
        switch_hdrs = [],
        data = [],
        xnu_data = [],
        xnu17_data = [],
        xnu27_data = [],
        switch_data = [],
        deps = [],
        includes = None,
        **kwargs):
    """Declare a kernel host_test with automatic header staging and XNU/switch data expansion."""
    copied = copy_switch_headers(switch_hdrs)
    test_srcs = copied + (srcs if srcs != None else [name + ".cpp"])
    all_data = list(data) + switch_files(*switch_data) + xnu_both(*xnu_data) + xnu_17(*xnu17_data) + xnu_27(*xnu27_data)
    test_deps = list(deps)
    if ":test_text" not in test_deps:
        test_deps.append(":test_text")
    if includes != None:
        kwargs["includes"] = includes
    elif copied:
        kwargs["includes"] = ["."]
    host_test(
        name = name,
        srcs = test_srcs,
        data = all_data,
        deps = test_deps,
        **kwargs
    )

def xnu_harness_lib(
        name,
        srcs = [],
        hdrs = [],
        switch_hdrs = [],
        strict_c11 = False,
        copts = [],
        includes = ["."],
        **kwargs):
    """Declare a host_library with optional staged switch headers and strict C11 warning flags."""
    copied = copy_switch_headers(switch_hdrs)
    all_copts = (STRICT_C11_COPTS if strict_c11 else []) + list(copts)
    host_library(
        name = name,
        srcs = copied + list(srcs),
        hdrs = hdrs,
        copts = all_copts,
        includes = includes,
        **kwargs
    )

def xnu_extract_both(prefix, xnu_src, cmd, trees = XNU_TREES, **kwargs):
    """Extract a snippet from both XNU trees into <prefix>_<tag>.h ({tag} is expanded in cmd)."""
    outs = []
    for tag, version in trees:
        out = "{}_{}.h".format(prefix, tag)
        native.genrule(
            name = "{}_{}".format(prefix, tag),
            srcs = ["//kernel/xnu-{}/{}".format(version, xnu_src)],
            outs = [out],
            cmd = cmd.replace("{tag}", tag),
            **kwargs
        )
        outs.append(out)
    return outs
