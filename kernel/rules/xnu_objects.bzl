"""XNU compiled natively: every object is its own rules_cc compile action on the kernel toolchain, so editing one XNU
source recompiles that object and relinks, nothing else.

A component (osfmk, bsd, ...) is one xnu_objects target over its table (<component>/objects.bzl): its objects in
make's link order, each compiled with XNU's recipe for the component and language (recipes_<config>.bzl, make's
CFLAGS + CWARNFLAGS, then the object's own copts, then the recipe's INCFLAGS, then the object's own includes: the
-I order decides which copy of a header wins), then the setsegname passes make runs on it.

Strings. Every path that reaches an object (DWARF names and directories, __FILE__) is written as make wrote it for
main's kernel, so the kernel stays bit-identical to the one the make flow linked: -fdebug-prefix-map (clang takes the
last match) and -fmacro-prefix-map (the most specific) map each input directory onto its old spelling (LEGACY), and
-fdebug-compilation-dir names make's object directory. Sources make compiled by a relative path (MIG, iig and
makesyscalls output, from the component's object directory) map their directory to "", and `-I .` (the object
directory) is spelled <gen>/. and maps to "./", as make's relative spellings were.

Placeholders in recipes and tables: {xnu} the XNU source, {export} EXPORT_HDRS, {gen} the component's generated
directory (make's `.`), {sdkroot} the kernel SDK root, {san} the sanitizer ignore lists, {tree} the kernel tree,
{owner_header} bsd's owner-data-volume.h, {kernel_virt_base} the IPSW kind's kernel window base.
"""

load("@bazel_skylib//rules:common_settings.bzl", "BuildSettingInfo")
load("@rules_cc//cc:find_cc_toolchain.bzl", "find_cc_toolchain", "use_cc_toolchain")
load("@rules_cc//cc/common:cc_common.bzl", "cc_common")
load("@xcode//:defs.bzl", "DEVELOPER_DIR", "XCODE_TOOLCHAIN")
load("//bazel/platforms:transitions.bzl", "kernel_transition", "outer_transition")
load("//ipsw:ipsw.bzl", "kernel_virt_base")
load("//kernel/rules:layout.bzl", "MOVED_ROOTS", "OLD_TREE", "PATH_ROOT", "tree_path")
load("//kernel/switch:objects.bzl", "SWITCH_ROOT", "switch_copts", "switch_objects", "switch_stats_copts", "with_kprof", "with_recorder")
load("//kernel/xnu-10063.141.1/config:recipes_development.bzl", _DEV_10063 = "DEVELOPMENT_RECIPES")
load("//kernel/xnu-10063.141.1/config:recipes_release.bzl", _REL_10063 = "RELEASE_RECIPES")
load("//kernel/xnu-12377.121.6/config:recipes_development.bzl", _DEV_12377 = "DEVELOPMENT_RECIPES")
load("//kernel/xnu-12377.121.6/config:recipes_release.bzl", _REL_12377 = "RELEASE_RECIPES")

XnuObjectsInfo = provider(
    doc = "A component's objects in link order, under the names make gave them.",
    fields = {
        "component": "osfmk, bsd, ... (config for the kernel's own objects)",
        "config": "the XNU kernel config (DEVELOPMENT, RELEASE)",
        "names": "make's object names (ast.o, IOService.cpo, ...), parallel to objects",
        "objects": "list of File, link order",
        "symbols": "per object, the names it defines (\"g _x\" global, \"a _x\" any), parallel to objects",
    },
)

XNU_COMPONENTS = ["osfmk", "bsd", "iokit", "libkern", "libsa", "pexpert", "san", "security"]

# make's spellings (main's kernel, built by make's xnu_build.py with -ffile-prefix-map=<execroot>=/switch-ios).
_ROOT = "/switch-ios"
_MAKE_OBJ = "out/native-a57/root-v1/tree/build/xnu/ios-obj"
_MAKE_BIN = "bazel-out/darwin_arm64-fastbuild/bin"
_LEGACY_COMMON = struct(
    export = ("{}/{}/{}/EXPORT_HDRS".format(_ROOT, _MAKE_BIN, _MAKE_OBJ), "{}/{}/EXPORT_HDRS".format(_ROOT, _MAKE_OBJ)),
    sdkroot = (
        "{}/{}/out/native-a57/root-v1/tree/.cache/fakeroot".format(_ROOT, _MAKE_BIN),
        _ROOT + "/out/native-a57/root-v1/tree/.cache/fakeroot",
    ),
    owner = ("{}/{}/out/native-a57/root-v1/tree/build/xnu".format(_ROOT, _MAKE_BIN), _ROOT + "/out/native-a57/root-v1/tree/build/xnu"),
    obj = ("{}/{}/{}".format(_ROOT, _MAKE_BIN, _MAKE_OBJ), "{}/{}".format(_ROOT, _MAKE_OBJ)),
)

_XNU_VERSIONS = {
    "10063.141.1": struct(
        recipes = {"DEVELOPMENT": _DEV_10063, "RELEASE": _REL_10063},
        legacy_xnu = (_ROOT + "/external/+http_archive+xnu", _ROOT + "/out/native-a57/root-v1/tree/.cache/xnu-work"),
        select_cond = "//kernel:xnu_10063_141_1",
    ),
    "12377.121.6": struct(
        recipes = {"DEVELOPMENT": _DEV_12377, "RELEASE": _REL_12377},
        legacy_xnu = (_ROOT + "/kernel/xnu-12377.121.6", _ROOT + "/kernel/xnu-12377.121.6"),
        select_cond = "//kernel:xnu_12377_121_6",
    ),
}

# The flags only the kernel toolchain's driver recipes add: never on XNU's own objects. (xnu_version_macro is on:
# XNU_<version>, which kernel/switch's code and hook headers test.)
_DRIVER_FEATURES = ["kernel_iokit_cxx", "kernel_osfmk_c", "kernel_warnings", "kernel_plain_asm"]

_LANG = {"c": "c", "cpp": "cxx", "s": "asm", "S": "asm"}

def _one(target):
    if type(target) == "list":
        return target[0] if target else None
    return target

def _files(attr):
    target = _one(attr)
    return target.files.to_list() if target else []

def _dir_of(files, suffix, what):
    """The directory a file group's files hang from: the prefix of the first path containing suffix."""
    for f in files:
        at = f.path.find(suffix)
        if at >= 0:
            return f.path[:at]
    fail("no {} ({}) in {}".format(what, suffix, [f.path for f in files[:3]]))

def _maps(places, gen, relative, legacy_xnu):
    """-fdebug-prefix-map/-fmacro-prefix-map flags: every input directory to its make spelling."""
    tree = [(tree_path(root), ("{}/{}/{}".format(PATH_ROOT, OLD_TREE, root),) * 2) for root in MOVED_ROOTS]
    tree.append((tree_path(SWITCH_ROOT), ("{}/{}".format(PATH_ROOT, SWITCH_ROOT),) * 2))
    pairs = [(places["{xnu}"], legacy_xnu)] + tree + [
        (places["{export}"], _LEGACY_COMMON.export),
        (places["{sdkroot}"], _LEGACY_COMMON.sdkroot),
        (places["{owner_dir}"], _LEGACY_COMMON.owner),
    ]
    flags = []
    for kind, index in (("debug", 0), ("macro", 1)):
        for path, legacy in pairs:
            flags.append("-f{}-prefix-map={}/={}/".format(kind, path, legacy[index]))
        flags.append("-f{}-prefix-map={}/={}".format(kind, gen.path, "" if relative else gen.legacy[index] + "/"))
        flags.append("-f{}-prefix-map={}/./=./".format(kind, gen.path))
    return flags

def _expand(values, places):
    out = []
    for value in values:
        for key, path in places.items():
            value = value.replace(key, path)
        out.append(value)
    return out

# make's assym.s rule, verbatim.
_ASSYM_SED = [
    "-e",
    "/^[[:space:]]*DEFINITION__define__/!d;{N;s/\\n//;}",
    "-e",
    "s/^[[:space:]]*DEFINITION__define__\\([^:]*\\):.*ascii.*\\\"[\\$]*\\([-0-9\\#]*\\)\\\".*$/#define \\1 \\2/",
    "-e",
    "p",
    "-e",
    "s/#//2",
    "-e",
    "s/^[[:space:]]*#define \\([A-Za-z0-9_]*\\)[[:space:]]*[\\$#]*\\([-0-9]*\\).*$/#define \\1_NUM \\2/",
]

def _genassym(ctx, feature_configuration, cc_toolchain, recipe, places, maps, compilation_context, ignorelists):
    flags = [f for f in _expand(recipe.flags, places) if f != "-c"]
    if [f for f in flags if f.startswith("-flto")]:
        flags.append("-fno-lto")
    flags += ["-fno-integrated-as", "-S"] + _expand(recipe.includes, places) + maps
    _, outputs = cc_common.compile(
        name = ctx.label.name + "_genassym",
        actions = ctx.actions,
        feature_configuration = feature_configuration,
        cc_toolchain = cc_toolchain,
        srcs = [ctx.file.genassym],
        user_compile_flags = flags,
        compilation_contexts = [compilation_context],
        additional_inputs = ignorelists,
    )
    assembly = outputs.objects[0]
    assym = ctx.actions.declare_file(ctx.label.name + "_assym/assym.s")
    ctx.actions.run_shell(
        inputs = [assembly],
        outputs = [assym],
        arguments = _ASSYM_SED + [assembly.path, assym.path],
        command = 'out="${@: -1}"; set -- "${@:1:$#-1}"; /usr/bin/sed "$@" > "$out"',
        mnemonic = "XnuAssym",
        progress_message = "Making assym.s from genassym.c's assembly",
    )
    return assym

def _symbols(ctx, obj, base):
    """The names one object defines, as kernel_names.py lists them (nm -g -U -j: "g", nm -U -j: "a")."""
    out = ctx.actions.declare_file("{}_symbols/{}.names".format(ctx.label.name, base))
    ctx.actions.run_shell(
        inputs = [obj],
        outputs = [out],
        arguments = [XCODE_TOOLCHAIN + "/nm", obj.path, out.path],
        command = """set -o pipefail
{ "$1" -g -U -j "$2" | /usr/bin/sed -n 's/^\\(_.*\\)$/g \\1/p'; "$1" -U -j "$2" | /usr/bin/sed -n 's/^\\(_.*\\)$/a \\1/p'; } > "$3"
""",
        env = {"DEVELOPER_DIR": DEVELOPER_DIR, "LC_ALL": "C", "PATH": "/usr/bin:/bin"},
        mnemonic = "XnuSymbols",
        progress_message = "Listing the names {} defines".format(base),
        execution_requirements = {"requires-darwin": ""},
    )
    return out

def _xnu_objects_impl(ctx):
    cc_toolchain = find_cc_toolchain(ctx)
    feature_configuration = cc_common.configure_features(
        ctx = ctx,
        cc_toolchain = cc_toolchain,
        requested_features = ctx.features,
        unsupported_features = ctx.disabled_features + _DRIVER_FEATURES,
    )
    version = _XNU_VERSIONS[ctx.attr.xnu_version]
    config = ctx.attr.config
    recipes = version.recipes[config]
    comp = ctx.attr.component
    xnu = ctx.label.package.rpartition("/")[0]
    gen_srcs = _files(ctx.attr.gen_srcs)
    gen_hdrs = _files(ctx.attr.gen_hdrs)
    export_hdrs = _files(ctx.attr.export_hdrs)
    sdkroot = _files(ctx.attr.sdkroot)
    owner = _one(ctx.attr.owner_header).files.to_list()[0]
    ignorelists = _files(ctx.attr.ignorelists)
    objdir = "{}_ARM64_BCM2837".format(config)
    if comp == "config":
        gen_path = gen_srcs[0].dirname
        legacy_gen = tuple([v + "/" + objdir for v in _LEGACY_COMMON.obj])
    else:
        gen_path = _dir_of(gen_hdrs, "/meta_features.h", "meta_features.h")
        legacy_gen = tuple(["{}/{}/{}/{}".format(v, objdir, comp, config) for v in _LEGACY_COMMON.obj])
    gen = struct(path = gen_path, legacy = legacy_gen)
    places = {
        "{export}": _dir_of(export_hdrs, "/EXPORT_HDRS/", "EXPORT_HDRS") + "/EXPORT_HDRS",
        "{kernel_virt_base}": kernel_virt_base(ctx.attr._kind[BuildSettingInfo].value),
        "{gen}": gen_path,
        "{owner_dir}": owner.dirname,
        "{owner_header}": owner.path,
        "{san}": ignorelists[0].dirname,
        "{sdkroot}": _dir_of(sdkroot, "/usr/local/include/", "the SDK root's usr/local/include"),
        "{tree}/": tree_path(""),
        "{xnu}": xnu,
    }
    maps = _maps(places, gen, ctx.attr.gen_relative, version.legacy_xnu) + [
        "-fdebug-compilation-dir=" + legacy_gen[0],
    ]

    headers = depset(
        gen_hdrs + export_hdrs + sdkroot + [owner] + ctx.files.tree_headers,
        transitive = [t.files for t in ctx.attr.xnu_headers],
    )
    compilation_context = cc_common.create_compilation_context(headers = headers)

    asm_includes = []
    if ctx.file.genassym:
        assym = _genassym(
            ctx,
            feature_configuration,
            cc_toolchain,
            recipes["{}_c".format(comp)],
            places,
            maps,
            compilation_context,
            ignorelists,
        )
        compilation_context = cc_common.create_compilation_context(headers = depset([assym], transitive = [headers]))
        asm_includes = ["-I", assym.dirname]

    by_path = {}
    for f in ctx.files.srcs:
        if not f.short_path.startswith(xnu + "/"):
            fail("{}: {} is not in {}".format(ctx.label, f.short_path, xnu))
        by_path[f.short_path[len(xnu) + 1:]] = f
    for f in gen_srcs:
        if f.path.startswith(gen_path + "/"):
            by_path["gen:" + f.path[len(gen_path) + 1:]] = f
    for f in ctx.files.switch_srcs:
        if f.short_path.startswith(SWITCH_ROOT + "/"):
            by_path["switch:" + f.short_path[len(SWITCH_ROOT) + 1:]] = f
        else:
            by_path["switch://" + f.short_path] = f

    stats_extra = {}
    if config == "DEVELOPMENT" and ctx.attr._diagnostics[BuildSettingInfo].value:
        stats_extra = switch_stats_copts(
            comp,
            ctx.attr._stats_sched[BuildSettingInfo].value,
            ctx.attr._stats_frame[BuildSettingInfo].value,
            ctx.attr._stats_io[BuildSettingInfo].value,
        )

    groups, order = {}, []
    sources = []
    for entry in ctx.attr.objects:
        src = by_path.get(entry)
        if not src:
            fail("{}: no source for {} (srcs, gen_srcs)".format(ctx.label, entry))
        lang = _LANG.get(src.extension)
        if not lang:
            fail("{}: {} is not C, C++ or assembly".format(ctx.label, entry))
        recipe = recipes.get("{}_{}".format("kernel" if comp == "config" else comp, lang))
        if not recipe:
            fail("{}: no recipe {}_{} for config {}".format(ctx.label, comp, lang, config))
        includes = _expand(recipe.includes, places)
        if lang == "asm" and asm_includes:
            at = includes.index(gen_path + "/.") + 1
            includes = includes[:at] + asm_includes + includes[at:]
        flags = (
            _expand(recipe.flags, places) +
            _expand(ctx.attr.copts.get(entry, []), places) +
            stats_extra.get(entry, []) +
            includes +
            _expand(ctx.attr.includes.get(entry, []), places) +
            ["-I", tree_path(SWITCH_ROOT + "/include")] +
            maps
        )
        key = "\n".join(flags)
        if entry.startswith("switch:"):
            key = entry.rpartition("/")[0] + "\n" + key
        if key not in groups:
            groups[key] = struct(name = "{}_{}".format(ctx.label.name, len(order)), flags = flags, srcs = [])
            order.append(key)
        groups[key].srcs.append(src)
        sources.append((entry, src))

    compiled = {}
    for key in order:
        group = groups[key]
        _, outputs = cc_common.compile(
            name = group.name,
            actions = ctx.actions,
            feature_configuration = feature_configuration,
            cc_toolchain = cc_toolchain,
            srcs = group.srcs,
            user_compile_flags = group.flags,
            compilation_contexts = [compilation_context],
            additional_inputs = ignorelists,
        )
        objects = outputs.objects
        if len(objects) != len(group.srcs):
            fail("{}: {} sources, {} objects".format(ctx.label, len(group.srcs), len(objects)))
        for src, obj in zip(group.srcs, objects):
            compiled[src] = obj

    objects, names, symbols = [], [], []
    setsegname = ctx.executable.setsegname
    for entry, src in sources:
        obj = compiled[src]
        stem = "switch/" + entry[len("switch:"):].lstrip("/") if entry.startswith("switch:") else src.basename
        base = stem.rpartition(".")[0] + (".cpo" if src.extension == "cpp" else ".o")
        for i, spec in enumerate(ctx.attr.segments.get(entry, [])):
            renamed = ctx.actions.declare_file("{}_seg/{}.{}".format(ctx.label.name, base, i))
            args = ctx.actions.args()
            args.add_all(spec.split(" "))
            args.add("-o", renamed)
            args.add(obj)
            ctx.actions.run(
                executable = setsegname,
                arguments = [args],
                inputs = [obj],
                outputs = [renamed],
                mnemonic = "XnuSetSegName",
                progress_message = "setsegname {} {}".format(spec, base),
            )
            obj = renamed
        objects.append(obj)
        names.append(base)
        symbols.append(_symbols(ctx, obj, base))
    return [
        DefaultInfo(files = depset(objects)),
        XnuObjectsInfo(component = comp, objects = objects, names = names, symbols = symbols, config = config),
    ]

xnu_objects_rule = rule(
    implementation = _xnu_objects_impl,
    doc = "One XNU component's objects (see the file's docstring), compiled for the kernel platform.",
    cfg = kernel_transition,
    attrs = {
        "component": attr.string(mandatory = True),
        "config": attr.string(default = "DEVELOPMENT", values = ["DEVELOPMENT", "RELEASE"]),
        "copts": attr.string_list_dict(doc = "per object: flags after the recipe's (make's _CFLAGS_ADD, _CWARNFLAGS_ADD)"),
        "export_hdrs": attr.label(mandatory = True, allow_files = True, cfg = outer_transition),
        "gen_hdrs": attr.label(allow_files = True, cfg = outer_transition, doc = "the component's generated headers"),
        "gen_relative": attr.bool(default = True, doc = "make compiled gen: sources by a relative path"),
        "gen_srcs": attr.label(allow_files = True, cfg = outer_transition, doc = "generated sources (gen:...)"),
        "genassym": attr.label(allow_single_file = [".c"], doc = "osfmk only: genassym.c (assym.s)"),
        "ignorelists": attr.label(mandatory = True, allow_files = True, cfg = outer_transition),
        "includes": attr.string_list_dict(doc = "per object: flags after the recipe's INCFLAGS (make's _INCFLAGS)"),
        "objects": attr.string_list(mandatory = True, doc = "XNU-relative sources (or gen:<path>, switch:<path>), link order"),
        "owner_header": attr.label(mandatory = True, allow_single_file = True, cfg = outer_transition),
        "sdkroot": attr.label(mandatory = True, allow_files = True, cfg = outer_transition),
        "segments": attr.string_list_dict(doc = "per object: setsegname passes (arguments), in order"),
        "setsegname": attr.label(mandatory = True, executable = True, cfg = "exec"),
        "srcs": attr.label_list(allow_files = [".c", ".cpp", ".s"], doc = "the vendored sources objects names"),
        "switch_srcs": attr.label_list(allow_files = [".c", ".cpp", ".s", ".S"], doc = "kernel/switch's sources (switch:<path>)"),
        "tree_headers": attr.label_list(allow_files = True, doc = "the kernel tree's headers XNU includes"),
        "xnu_headers": attr.label_list(allow_files = True, doc = "XNU's source headers (every component's :headers)"),
        "xnu_version": attr.string(mandatory = True, values = _XNU_VERSIONS.keys()),
        "_allowlist_function_transition": attr.label(default = "@bazel_tools//tools/allowlists/function_transition_allowlist"),
        "_diagnostics": attr.label(default = "//bazel:diagnostics"),
        "_kind": attr.label(default = "//ipsw:kind"),
        "_stats_frame": attr.label(default = "//bazel:stats_frame"),
        "_stats_io": attr.label(default = "//bazel:stats_io"),
        "_stats_sched": attr.label(default = "//bazel:stats_sched"),
    },
    toolchains = use_cc_toolchain(),
    fragments = ["cpp"],
)

def by_profile(development, release):
    return select({
        "//bazel:release": release,
        "//conditions:default": development,
    })

def xnu_selected_only(version):
    return select({
        _XNU_VERSIONS[version].select_cond: [],
        "//conditions:default": ["@platforms//:incompatible"],
    })

def xnu_objects_for(version, name, component, table, release, extra_copts = None, srcs = None, **kwargs):
    pkg = "//kernel/xnu-" + version
    inputs_prefix = pkg + ":"
    inputs = {
        "gen_hdrs": inputs_prefix + "gen_{}_hdrs".format(component),
        "gen_srcs": inputs_prefix + "gen_{}_srcs".format(component),
    }
    inputs.update(kwargs)

    ours = component if name == "objects" else None
    if extra_copts:
        own_copts = {k: extra_copts.get(k, []) + table.copts.get(k, []) for k in table.objects}
        release_copts = {k: extra_copts.get(k, []) + release.copts.get(k, []) for k in release.objects}
    else:
        own_copts = table.copts
        release_copts = release.copts
    xnu_objects_rule(
        name = name,
        xnu_version = version,
        component = component,
        config = by_profile("DEVELOPMENT", "RELEASE"),
        objects = by_profile(switch_objects(ours, table.objects), switch_objects(ours, release.objects)),
        copts = select({
            "//kernel:kprof_recorder_debug": with_recorder(component, with_kprof(component, switch_copts(ours, own_copts))),
            "//kernel:kprof_debug": with_kprof(component, switch_copts(ours, own_copts)),
            "//kernel:recorder_debug": with_recorder(component, switch_copts(ours, own_copts)),
            "//bazel:release": switch_copts(ours, release_copts),
            "//conditions:default": switch_copts(ours, own_copts),
        }),
        includes = by_profile(table.includes, release.includes),
        segments = by_profile(table.segments, release.segments),
        target_compatible_with = xnu_selected_only(version),
        srcs = srcs if srcs != None else native.glob(["**/*.c", "**/*.cpp", "**/*.s"], allow_empty = True),
        switch_srcs = ["//kernel/switch:srcs"],
        export_hdrs = inputs_prefix + "export_hdrs",
        sdkroot = inputs_prefix + "sdkroot_files",
        setsegname = inputs_prefix + "setsegname",
        ignorelists = pkg + "/san:ignorelists",
        owner_header = pkg + "/bsd:owner_header",
        xnu_headers = ["{}/{}:headers".format(pkg, c) for c in XNU_COMPONENTS] + [
            inputs_prefix + "external_headers",
        ],
        tree_headers = [
            "//diagnostics/switch:headers",
            "//drivers/NativeSwitchBlock:headers",
            "//kits/VerifiedRoot:headers",
            "//kernel/switch:headers",
        ],
        tags = [
            "kernel",
            "no-lint",
        ],
        **inputs
    )
