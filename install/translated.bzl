"""iOS 27's translated parts as Bazel actions (tools/install/translate.py): each role's pretranslate delta, and each
cryptex rebuilt from its delta, given its owners and sealed. A rerun after any failure redoes only what is missing.

They attach disk images, so they run unsandboxed: on a build host, or on this Mac under --config=noremote (.bazelrc
gives their mnemonics the remote and then the local strategy).
"""

load("//translate/arm64e/pretranslate:defs.bzl", "PretranslatedInfo")

# The IPSW's translated bytes are built and cached on the build hosts: their cache is the owner's own, private to him
# (his decision, 14 Nov 2026), so another output base or Mac takes them from there instead of translating again.
_REQUIREMENTS = {"requires-darwin": ""}

DeltaInfo = provider(
    doc = "A role's delta directory and its individually declared metadata files.",
    fields = {
        "role": "os, app_cryptex or system_cryptex",
        "dir": "File (directory): translated files and metadata",
        "manifest": "File: <role>.manifest.json",
        "trustcache": "File: <role>.trustcache",
        "cdhash_pairs": "File: <role>.cdhash-pairs",
        "cache_list": "File or None: a64x-cache-pretranslated.bin (system_cryptex only)",
        "metadata": "list of File: the small metadata files without files/",
    },
)

TranslatedCryptexInfo = provider(
    doc = "A rebuilt translated cryptex image and its sha256 sidecar.",
    fields = {
        "image": "File: the rebuilt cryptex image",
        "sha256": "File: the image's sha256 sidecar",
    },
)

def _pretranslate_resources(_os, _inputs):
    return {"cpu": 4, "memory": 4096}

def _pretranslated_delta_impl(ctx):
    info = ctx.attr.translator[PretranslatedInfo]
    out = ctx.actions.declare_directory(ctx.label.name)
    meta_prefix = ctx.label.name + "_meta/"
    manifest = ctx.actions.declare_file(meta_prefix + info.role + ".manifest.json")
    trustcache = ctx.actions.declare_file(meta_prefix + info.role + ".trustcache")
    cdhash_pairs = ctx.actions.declare_file(meta_prefix + info.role + ".cdhash-pairs")
    cache_list = ctx.actions.declare_file(meta_prefix + "a64x-cache-pretranslated.bin") if info.role == "system_cryptex" else None
    metadata = [f for f in (manifest, trustcache, cdhash_pairs, cache_list) if f]
    args = ctx.actions.args()
    args.add("delta")
    args.add("--role", info.role)
    args.add("--image", ctx.file.image)
    args.add("--pins", ctx.file.pins)
    args.add("--driver", info.driver)
    args.add("--tool", info.tool)
    args.add_all(info.apple_trustcaches, before_each = "--apple-trustcache")
    if info.edits:
        args.add("--edits", info.edits)
    if info.splices:
        args.add("--splices", info.splices)
    if info.bolt_profile:
        args.add("--bolt-profile", info.bolt_profile)
    if info.opt_kb:
        args.add("--opt-kb", str(info.opt_kb))
    pairs = [delta[DeltaInfo] for delta in ctx.attr.pairs]
    for pair in pairs:
        args.add("--cdhash-pairs", pair.cdhash_pairs)
    args.add("--manifest-out", manifest)
    args.add("--trustcache-out", trustcache)
    args.add("--cdhash-pairs-out", cdhash_pairs)
    if cache_list:
        args.add("--cache-list-out", cache_list)
    args.add("--out", out.path)
    extra_inputs = [f for f in (info.edits, info.splices, info.bolt_profile) if f]
    ctx.actions.run(
        executable = ctx.executable._translate,
        arguments = [args],
        inputs = [ctx.file.image, ctx.file.pins] + info.apple_trustcaches + extra_inputs + [pair.cdhash_pairs for pair in pairs],
        tools = [info.driver_run, info.tool_run],
        outputs = [out] + metadata,
        mnemonic = "Pretranslate",
        progress_message = "Translating %s's arm64e code to arm64 (%%{label})" % info.role,
        resource_set = _pretranslate_resources,
        execution_requirements = _REQUIREMENTS,
    )
    return [
        DefaultInfo(files = depset([out])),
        DeltaInfo(
            role = info.role,
            dir = out,
            manifest = manifest,
            trustcache = trustcache,
            cdhash_pairs = cdhash_pairs,
            cache_list = cache_list,
            metadata = metadata,
        ),
        OutputGroupInfo(
            manifest = depset([manifest]),
            trustcache = depset([trustcache]),
            cdhash_pairs = depset([cdhash_pairs]),
            cache_list = depset([cache_list] if cache_list else []),
            metadata = depset(metadata),
        ),
    ]

pretranslated_delta = rule(
    implementation = _pretranslated_delta_impl,
    doc = "One role's delta: the translated files, their manifest, trust module and cdhash pairs (translate_tree).",
    attrs = {
        "image": attr.label(mandatory = True, allow_single_file = True, doc = "the decrypted member"),
        "pins": attr.label(mandatory = True, allow_single_file = True, doc = "the IPSW's pins: the System volume's UUID"),
        "translator": attr.label(mandatory = True, providers = [PretranslatedInfo]),
        "pairs": attr.label_list(providers = [DeltaInfo], doc = "the deltas whose cdhash pairs the dyld cache takes"),
        "_translate": attr.label(default = "//tools/install:translate", executable = True, cfg = "exec"),
    },
)

def _pretranslated_updates_impl(ctx):
    out = ctx.actions.declare_directory(ctx.label.name)
    delta = ctx.attr.delta[DeltaInfo]
    args = ctx.actions.args()
    args.add("updates")
    args.add("--delta", delta.dir.path)
    args.add("--role", delta.role)
    args.add("--pinned", ctx.file.pinned)
    args.add("--out", out.path)
    ctx.actions.run(
        executable = ctx.executable._translate,
        arguments = [args],
        inputs = [delta.dir, ctx.file.pinned],
        outputs = [out],
        mnemonic = "PretranslatedUpdates",
        progress_message = "Taking the boot package's translated updates from %{label}'s delta",
    )
    return [DefaultInfo(files = depset([out]))]

pretranslated_updates = rule(
    implementation = _pretranslated_updates_impl,
    doc = "The delta's translations of the files the pinned update list names, at their System paths, and the list: " +
          "what //deploy:sd and //install:sd place under Data's Switch/pretranslated-updates (pretranslate.py).",
    attrs = {
        "delta": attr.label(mandatory = True, providers = [DeltaInfo]),
        "pinned": attr.label(mandatory = True, allow_single_file = True, doc = "ipsw/pretranslated/<kind>/os.updates.json"),
        "_translate": attr.label(default = "//tools/install:translate", executable = True, cfg = "exec"),
    },
)

def _translated_cryptex_impl(ctx):
    image = ctx.actions.declare_file(ctx.label.name + "/" + ctx.file.image.basename)
    sha256 = ctx.actions.declare_file(ctx.label.name + "/" + ctx.file.image.basename + ".sha256")
    delta = ctx.attr.delta[DeltaInfo].dir
    args = ctx.actions.args()
    args.add("cryptex")
    args.add("--image", ctx.file.image)
    args.add("--delta", delta.path)
    args.add("--role", ctx.attr.role)
    args.add("--pins", ctx.file.pins)
    args.add("--apfs-tool", ctx.file.apfs_tool)
    args.add("--out", image)
    args.add("--sha256", sha256)
    ctx.actions.run(
        executable = ctx.executable._translate,
        arguments = [args],
        inputs = [ctx.file.image, ctx.file.pins, delta],
        tools = [ctx.file.apfs_tool],
        outputs = [image, sha256],
        mnemonic = "TranslatedCryptex",
        progress_message = "Rebuilding and sealing the translated %s (%%{label})" % ctx.attr.role,
        execution_requirements = _REQUIREMENTS,
    )
    return [
        DefaultInfo(files = depset([image])),
        TranslatedCryptexInfo(image = image, sha256 = sha256),
        OutputGroupInfo(sha256 = depset([sha256])),
    ]

translated_cryptex = rule(
    implementation = _translated_cryptex_impl,
    doc = "A cryptex with its delta in place, Apple's owners, sealed and fitted, under the member's own file name; " +
          "its sha256 in TranslatedCryptexInfo and OutputGroupInfo(sha256).",
    attrs = {
        "image": attr.label(mandatory = True, allow_single_file = True, doc = "the decrypted member"),
        "delta": attr.label(mandatory = True, providers = [DeltaInfo], doc = "its pretranslated_delta"),
        "role": attr.string(mandatory = True, values = ["app_cryptex", "system_cryptex"]),
        "pins": attr.label(mandatory = True, allow_single_file = True, doc = "the IPSW's pins: the cryptex's UUID"),
        "apfs_tool": attr.label(mandatory = True, cfg = "exec", allow_single_file = True),
        "_translate": attr.label(default = "//tools/install:translate", executable = True, cfg = "exec"),
    },
)

def _packed_image_impl(ctx):
    out = ctx.actions.declare_directory(ctx.label.name)
    args = ctx.actions.args()
    args.add("--out", out.path)
    args.add("--apfs-tool", ctx.file.apfs_tool.path)
    input_sets = []
    for name, target in sorted(ctx.attr.inputs.items()):
        if DeltaInfo in target and target[DeltaInfo].role != "os":
            delta = target[DeltaInfo]
            args.add("--" + name.replace("_", "-"), delta.manifest.dirname)
            input_sets.append(depset(delta.metadata))
            continue
        if TranslatedCryptexInfo in target:
            cryptex = target[TranslatedCryptexInfo]
            args.add("--" + name.replace("_", "-"), cryptex.image.path)
            input_sets.append(depset([cryptex.image, cryptex.sha256]))
            continue
        found = target[DefaultInfo].files.to_list()
        if len(found) > 1:
            fail("{} ({}) must be one file or directory, not {}".format(name, target.label, len(found)))
        if found:
            args.add("--" + name.replace("_", "-"), found[0].path)
            input_sets.append(target[DefaultInfo].files)
            input_sets.append(target[DefaultInfo].default_runfiles.files)
    for extra in ctx.attr.extra_inputs:
        input_sets.append(extra[DefaultInfo].files)
        input_sets.append(extra[DefaultInfo].default_runfiles.files)
    ctx.actions.run(
        executable = ctx.executable._pack,
        arguments = [args],
        inputs = depset(transitive = input_sets),
        tools = [ctx.file.apfs_tool],
        outputs = [out],
        mnemonic = "ImagePack",
        progress_message = "Composing, populating and packing the install image (%{label})",
        execution_requirements = _REQUIREMENTS,
    )
    return [DefaultInfo(files = depset([out]))]

packed_image = rule(
    implementation = _packed_image_impl,
    doc = "Compose, populate, prove fit and pack one iOS version's NAME.SII.* folder as a Bazel action.",
    attrs = {
        "inputs": attr.string_keyed_label_dict(allow_files = True),
        "extra_inputs": attr.label_list(allow_files = True),
        "apfs_tool": attr.label(mandatory = True, cfg = "exec", allow_single_file = True),
        "_pack": attr.label(default = "//tools/install:pack_action", executable = True, cfg = "exec"),
    },
)
