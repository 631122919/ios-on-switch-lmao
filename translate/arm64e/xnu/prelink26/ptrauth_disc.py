#!/usr/bin/env python3
"""ptrauth string discriminators (clang's __builtin_ptrauth_string_discriminator), computed by clang itself:
one generated C file, compiled for arm64e and run on this Mac. Cached in the work directory (disc-cache.json)."""
import json, os, subprocess, sys, tempfile
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import paths


def discriminators(names, cache_path=None, clang=None, macosx_sdk=None):
    cache_file = cache_path if cache_path is not None else paths.work("disc-cache.json")
    cache = json.load(open(cache_file)) if cache_file and os.path.exists(cache_file) else {}
    todo = sorted(set(n for n in names if n not in cache))
    if todo:
        compiler = clang or paths.CLANG
        sdk = macosx_sdk or paths.MACOSX_SDK
        if compiler:
            cmd = [compiler] + (["-isysroot", sdk] if sdk else [])
        else:
            cmd = ["xcrun", "clang"]
        with tempfile.TemporaryDirectory() as t:
            src = os.path.join(t, "d.c")
            with open(src, "w") as f:
                f.write("#include <stdio.h>\nint main(void){\n")
                for n in todo:
                    lit = n.replace("\\", "\\\\").replace('"', '\\"')
                    f.write('printf("%%u\\n", (unsigned)__builtin_ptrauth_string_discriminator("%s"));\n' % lit)
                f.write("return 0;}\n")
            subprocess.run(cmd + ["-arch", "arm64e", "-O0", "-o", os.path.join(t, "d"), src], check=True)
            out = subprocess.run([os.path.join(t, "d")], capture_output=True, text=True, check=True).stdout.split()
        for n, v in zip(todo, out):
            cache[n] = int(v)
        if cache_file:
            json.dump(cache, open(cache_file, "w"))
    return {n: cache[n] for n in names}
