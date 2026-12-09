"""Analysis tests of what the seed's actions are keyed on, over stand-in inputs (no IPSW is fetched)."""

load("@bazel_skylib//lib:unittest.bzl", "analysistest", "asserts")

def _actions(env, mnemonic):
    return [a for a in analysistest.target_actions(env) if a.mnemonic == mnemonic]

def _names(action):
    return [f.short_path for f in action.inputs.to_list()]

def _ours(names):
    return [p for p in names if not p.startswith("../")]

def _crawl_impl(ctx):
    env = analysistest.begin(ctx)
    (names,) = _actions(env, "M2vLibraryNames")
    stray = [p for p in _ours(_names(names)) if "/crawl/tree/" not in p and not p.startswith("drivers/")]
    asserts.equals(env, [], stray, "the names' inputs beyond the tree and the tool")
    return analysistest.end(env)

_crawl_test = analysistest.make(_crawl_impl)

def _crawl_apps_impl(ctx):
    env = analysistest.begin(ctx)
    (extract,) = _actions(env, "ExtractAppMetallibs")
    asserts.true(env, any([p.endswith(".ipa") for p in _names(extract)]), "ExtractAppMetallibs reads the .ipa")
    (overlay,) = _actions(env, "MetalSeedInputs")
    asserts.equals(env, [], [p for p in _names(overlay) if p.endswith(".ipa")], "overlay reads extracted dir, not .ipa")
    asserts.equals(env, [], [p for p in _names(overlay) if "/crawl/tree/" in p], "overlay does not copy crawl_tree")
    (emb,) = _actions(env, "MetalSeedEmbedded")
    asserts.equals(env, [], [p for p in _names(emb) if "/crawl/tree/" in p], "embedded overlay does not copy crawl_tree")
    (names,) = _actions(env, "M2vLibraryNames")
    asserts.equals(env, [], [p for p in _names(names) if "_embedded_overlay" in p], "names ignores embedded overlay")
    return analysistest.end(env)

_crawl_apps_test = analysistest.make(_crawl_apps_impl)

def _seed_impl(ctx):
    env = analysistest.begin(ctx)
    (replies,) = _actions(env, "MetalSeedReplies")
    asserts.equals(env, [], [p for p in _names(replies) if "/base/" in p or "/tools/" in p], "the replies read no tools")
    (check,) = _actions(env, "MetalSeedCheck")
    asserts.true(env, [p for p in _names(check) if "/base/" in p] != [], "the bundle is checked")
    validation = analysistest.target_under_test(env)[OutputGroupInfo]._validation.to_list()
    (native_check,) = _actions(env, "MetalNativeCoverage")
    asserts.equals(
        env,
        check.outputs.to_list() + native_check.outputs.to_list(),
        validation,
        "compiler identity and native coverage are validation actions",
    )
    native_buckets = _actions(env, "MetalNativeBucket")
    asserts.equals(env, 4, len(native_buckets))
    for bucket in native_buckets:
        names = _names(bucket)
        asserts.equals(
            env,
            ["gpu/seed/test/tools/raw/libmock_iokit.dylib", "gpu/seed/test/tools/raw/native-seed"],
            sorted([p for p in names if "/tools/raw/" in p]),
            "native compilation reads native-seed and the mock of the raw tools",
        )
        asserts.equals(
            env,
            [],
            [p for p in names if p.endswith("MANIFEST.json")],
            "native compilation does not read the runtime stack",
        )
        asserts.true(env, "--store" in bucket.argv, "native compilation sees generic libraries")
        asserts.equals(env, 1, len([p for p in names if p.endswith(".log")]), "one native bucket input")
    (native_stamp,) = _actions(env, "MetalNativeStamp")
    asserts.true(
        env,
        [p for p in _names(native_stamp) if p.endswith("MANIFEST.json")] != [],
        "native stamping reads the current runtime identity",
    )
    return analysistest.end(env)

_seed_test = analysistest.make(_seed_impl)

def _seed_apps_impl(ctx):
    env = analysistest.begin(ctx)
    # 4 base + 2 app + 1 embedded = 7 native buckets
    native_buckets = _actions(env, "MetalNativeBucket")
    asserts.equals(env, 7, len(native_buckets))
    for i, bucket in enumerate(native_buckets):
        overlays = sorted([f.basename for f in bucket.inputs.to_list() if f.is_directory])
        if i < 4:
            asserts.equals(env, [], overlays, "base native bucket {} reads no app or embedded overlay".format(i))
        elif i < 6:
            asserts.equals(env, ["crawl_apps_apps_overlay"], overlays, "app native bucket {} reads apps overlay".format(i))
        else:
            asserts.equals(env, ["crawl_apps_embedded_overlay"], overlays, "embedded native bucket reads embedded overlay")
    return analysistest.end(env)

_seed_apps_test = analysistest.make(_seed_apps_impl)

def _seed_release_impl(ctx):
    env = analysistest.begin(ctx)
    (check,) = _actions(env, "MetalNativeCoverage")
    asserts.true(env, "--strict" in check.argv, "release requires complete observed native render coverage")
    return analysistest.end(env)

_seed_release_test = analysistest.make(_seed_release_impl, config_settings = {
    str(Label("//bazel:profile")): "release",
})

_PROBE_TOOLS = ["directpack", "libmock_iokit.dylib"]
_OWN_TOOLS = _PROBE_TOOLS + ["own.metallib", "context.log"]

def _probe_read(path, i, own_index):
    """Whether bucket i's probe may read `path`: what can change the records it makes, and its own tool."""
    tools = _OWN_TOOLS if i == own_index else _PROBE_TOOLS
    return (
        path.endswith("/split/bucket{}.log".format(i)) or
        path == "drivers/TegraGM20BMetal/pack/directbucket.py" or
        path in ["gpu/seed/test/tools/raw/" + t for t in tools] or
        path.startswith(("gpu/seed/test/crawl/tree/", "gpu/seed/test/device/")) or
        (path.startswith("tools/gpu/") and "probe" in path)
    )

def _pack_impl(ctx):
    env = analysistest.begin(ctx)
    probes = _actions(env, "MetalRawProbe")
    # 64 shared + 1 apps + 1 own = 66
    asserts.equals(env, 66, len(probes))
    for i, probe in enumerate(probes):
        names = _ours(_names(probe))
        lines = [p for p in names if "/split/" in p]
        asserts.equals(env, ["bucket{}.log".format(i)], [p.rpartition("/")[2] for p in lines], "one bucket's states")
        asserts.equals(env, [], [p for p in names if not _probe_read(p, i, 65)], "bucket {} reads beyond its records' makers".format(i))
        asserts.equals(env, [], [p for p in names if p.endswith("MANIFEST.json")], "a probe reads no stack key")
        asserts.true(env, probe.outputs.to_list()[0].basename == "bucket{}".format(i), "named as make_pack.py knows it")
        if i == 65:
            asserts.true(env, "--own" in probe.argv, "own bucket runs with --own")
            asserts.equals(env, [], [p for p in names if "/device/" in p], "own bucket ignores device libraries")
        else:
            asserts.true(env, "--no-own" in probe.argv, "shared/apps bucket {} runs with --no-own".format(i))
            for library in (
                "crawl/tree/data/0.metallib",
                "device/1.metallib",
                "crawl/tree/root/System/Library/PrivateFrameworks/RenderBox.framework/default.metallib",
            ):
                asserts.true(env, "gpu/seed/test/" + library in names, "native compiler input " + library)
            asserts.true(env, "--data" in probe.argv, "harvested libraries reach the native probe")
    for mnemonic in ("MetalRawSplit", "MetalRawLink"):
        (action,) = _actions(env, mnemonic)
        asserts.equals(env, [], [p for p in _names(action) if p.endswith("MANIFEST.json")], mnemonic + " reads no key")
    (link,) = _actions(env, "MetalRawLink")
    asserts.true(env, any([p.startswith("tools/gpu/pack_link") for p in _names(link)]), "direct pack_link tool")
    asserts.equals(env, 66, len([f for f in link.inputs.to_list() if f.is_directory]), "every bucket's probe runs")
    (stamp,) = _actions(env, "MetalRawStamp")
    asserts.true(env, [p for p in _names(stamp) if p.endswith("MANIFEST.json")] != [], "the stamp reads the key")
    return analysistest.end(env)

_pack_test = analysistest.make(_pack_impl)

def _pack_link_runfiles_impl(ctx):
    env = analysistest.begin(ctx)
    files = [f.short_path for f in analysistest.target_under_test(env)[DefaultInfo].default_runfiles.files.to_list()]
    asserts.true(env, "drivers/TegraGM20BMetal/pack/splits.py" in files, "pack_link carries splits.py")
    asserts.false(env, "drivers/TegraGM20BMetal/pack/ca/context-24B119.json" in files, "pack_link excludes CA tables")
    return analysistest.end(env)

_pack_link_runfiles_test = analysistest.make(_pack_link_runfiles_impl)

def _pack_apps_impl(ctx):
    env = analysistest.begin(ctx)
    probes = _actions(env, "MetalRawProbe")
    # 64 shared + 1 apps (64) + 1 own (65) + 1 embedded (66) = 67
    asserts.equals(env, 67, len(probes))
    for i, probe in enumerate(probes):
        overlays = sorted([f.basename for f in probe.inputs.to_list() if f.is_directory])
        if i == 64:
            asserts.equals(env, ["crawl_apps_apps_overlay"], overlays, "apps bucket reads apps overlay")
        elif i == 66:
            asserts.equals(env, ["crawl_apps_embedded_overlay"], overlays, "embedded bucket reads embedded overlay")
        else:
            asserts.equals(env, [], overlays, "bucket {} reads no app or embedded overlay".format(i))
    return analysistest.end(env)

_pack_apps_test = analysistest.make(_pack_apps_impl)

def seed_inputs_tests(name, crawl, crawl_apps, pack, pack_apps, seed, seed_apps):
    _crawl_test(name = name + "_crawl", target_under_test = crawl)
    _crawl_apps_test(name = name + "_crawl_apps", target_under_test = crawl_apps)
    _seed_test(name = name + "_seed", target_under_test = seed)
    _seed_apps_test(name = name + "_seed_apps", target_under_test = seed_apps)
    _seed_release_test(name = name + "_release", target_under_test = seed)
    _pack_test(name = name + "_pack", target_under_test = pack)
    _pack_link_runfiles_test(name = name + "_pack_link_runfiles", target_under_test = "//tools/gpu:pack_link")
    _pack_apps_test(name = name + "_pack_apps", target_under_test = pack_apps)
    native.test_suite(
        name = name,
        tests = [
            name + "_crawl",
            name + "_crawl_apps",
            name + "_seed",
            name + "_seed_apps",
            name + "_pack",
            name + "_pack_link_runfiles",
            name + "_pack_apps",
            name + "_release",
        ],
    )
