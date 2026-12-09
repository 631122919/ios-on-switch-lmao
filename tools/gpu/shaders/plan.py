"""Split the seed's work into buckets: the corpus's lines and, past depth `corpus`, the pipelines derive.py adds.

usage: plan.py --corpus <resolved corpus.log> --root <library root> [--overlay-root <dir>]...
               [--data-dir <dir>]... [--embedded-data-dir <dir>]... [--data <sha256>.metallib]...
               --qc <metallib> --qc-sha256 <pin> --depth <depth> --buckets <dir> --count N --store <store.json>
               --report <plan.json> [--apps N --base-store <store.json>]
               [--embedded-bucket --embedded-store <store.json>]

Every line goes to the bucket its program (its stages) hashes to, so a program's pipelines are made in one bucket and
a corpus edit rewrites only the buckets of the programs it adds lines to: the others' bucket-NNN.log keep their bytes,
and Bazel keeps their results. store.json names every library made from bytes by its sha256 (the bucket steps link
data/<sha256>.metallib to it without reading the libraries again).

Each crawled library is read and hashed once; base, app, and embedded stores are derived by filtering that single scan.
"""

import argparse
import hashlib
import json
import re
import sys
from collections import Counter
from pathlib import Path

from tools.gpu.shaders import derive
from tools.gpu.shaders.journal import kernel_links, parse_kernel, parse_render, parse_specialization
from tools.gpu.shaders.metallib import Function, functions

DEPTHS = ('corpus', 'wide', 'deep')
DERIVED = '# derived'
APPLICATION = 'lib=/Applications/'
DATA_LIB = re.compile(r'lib=data:([0-9a-f]{64})(?= |$)')


def _scan_root(root: Path, index: dict[str, list[Function]], by_sha: dict[str, str]) -> None:
    for path in sorted(p for p in root.rglob('*') if p.is_file()):
        content = path.read_bytes()
        rel = '/' + str(path.relative_to(root))
        by_sha[hashlib.sha256(content).hexdigest()] = str(path)
        found = functions(content)
        if found:
            index[rel] = found


def _scan_data(paths: list[Path], index: dict[str, list[Function]], by_sha: dict[str, str]) -> set[str]:
    shas: set[str] = set()
    for path in paths:
        content = path.read_bytes()
        digest = hashlib.sha256(content).hexdigest()
        shas.add(digest)
        by_sha[digest] = str(path)
        found = functions(content)
        if found:
            index['data:' + digest] = found
    return shas


def libraries(root: Path, data: list[Path]) -> tuple[dict[str, list[Function]], dict[str, str]]:
    """Map each library's journal spelling to its functions, and each one's sha256 to its file."""
    index: dict[str, list[Function]] = {}
    by_sha: dict[str, str] = {}
    _scan_root(root, index, by_sha)
    _scan_data(data, index, by_sha)
    return index, by_sha


def scan_all(
    root: Path,
    overlay_roots: list[Path],
    base_data: list[Path],
    embedded_data: list[Path],
) -> tuple[dict[str, list[Function]], dict[str, str], dict[str, str], dict[str, str], set[str]]:
    """Scan crawl root, overlays, base data, and embedded data once; derive base, app, and embedded stores."""
    index: dict[str, list[Function]] = {}
    base_by_sha: dict[str, str] = {}
    app_only_by_sha: dict[str, str] = {}
    embedded_only_by_sha: dict[str, str] = {}

    for path in sorted(p for p in root.rglob('*') if p.is_file()):
        content = path.read_bytes()
        rel = '/' + str(path.relative_to(root))
        digest = hashlib.sha256(content).hexdigest()
        if rel.startswith('/Applications/'):
            app_only_by_sha[digest] = str(path)
        else:
            base_by_sha[digest] = str(path)
        found = functions(content)
        if found:
            index[rel] = found

    _scan_data(base_data, index, base_by_sha)

    for overlay in overlay_roots:
        if overlay.is_dir():
            _scan_root(overlay, index, app_only_by_sha)

    embedded_shas = _scan_data(embedded_data, index, embedded_only_by_sha)

    app_store = {**base_by_sha, **app_only_by_sha}
    embedded_store = {**base_by_sha, **embedded_only_by_sha}
    return index, base_by_sha, app_store, embedded_store, embedded_shas


def lines_for(depth: str, corpus: list[str], index: dict[str, list[Function]]) -> dict[str, list[str]]:
    """Return the lines of each tier the depth takes."""
    tiers = {'corpus': [line for line in corpus if line[:2] in ('S ', 'R ', 'C ', 'D ')]}
    if depth == 'corpus':
        return tiers
    renders = [r for r in map(parse_render, corpus) if r]
    tiers['kernels'] = derive.kernels(index, [line for line in corpus if not line.startswith('D ')])
    tiers['targets'] = [r.text() for r in derive.targets(renders)]
    if depth == 'deep':
        tiers['neighbours'] = [r.text() for r in derive.neighbours(renders)]
    return tiers


def _identity(line: str) -> tuple:
    if line.startswith('D '):
        return ('D', line)
    render = parse_render(line)
    if render:
        return ('R', *render.key())
    kernel = parse_kernel(line)
    if kernel:
        return ('C', *kernel, kernel_links(line))
    return ('S', parse_specialization(line))


def _program(line: str) -> str:
    render = parse_render(line)
    if render:
        return ' | '.join(
            [
                render.vertex.text(),
                render.fragment.text() if render.fragment else '-',
                *(tag + ' ' + stage.text() for tag, stage in render.linked),
            ]
        )
    kernel = parse_kernel(line)
    if kernel:
        return ' | '.join([kernel[1].text(), *(tag + ' ' + stage.text() for tag, stage in kernel_links(line))])
    stage = parse_specialization(line)
    return stage.text() if stage else line


def bucket(
    tiers: dict[str, list[str]],
    count: int,
    apps: int = 0,
    embedded_shas: set[str] | frozenset[str] = frozenset(),
    embedded_bucket: bool = False,
) -> tuple[list[list[str]], Counter]:
    """Each distinct line once (the first tier that has it), in the bucket of its program (its stages).

    With `apps`, a program with an app's library goes to one of the `apps` buckets after `count`.
    With `embedded_bucket`, a program referencing an embedded library sha goes to the last bucket.
    """
    extra_embedded = 1 if embedded_bucket else 0
    total = count + apps + extra_embedded
    buckets: list[list[str]] = [[] for _ in range(total)]
    derived: list[list[str]] = [[] for _ in range(total)]
    seen, kept = set(), Counter()
    for tier, lines in tiers.items():
        for line in lines:
            identity = _identity(line)
            if identity in seen:
                continue
            seen.add(identity)
            kept[tier, line[0]] += 1
            program = _program(line)
            number = int.from_bytes(hashlib.sha256(program.encode()).digest()[:4], 'little')
            into = buckets if tier == 'corpus' else derived
            if extra_embedded and embedded_shas and any(sha in embedded_shas for sha in DATA_LIB.findall(program)):
                slot = count + apps
            elif apps and APPLICATION in program:
                slot = count + number % apps
            else:
                slot = number % count
            into[slot].append(line)
    return [[*s, DERIVED, *d] for s, d in zip(buckets, derived, strict=True)], kept


def main() -> None:
    """Write the buckets, store JSONs and the plan's report."""
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--corpus', type=Path, required=True)
    parser.add_argument('--root', type=Path, required=True)
    parser.add_argument('--overlay-root', type=Path, action='append', default=[])
    parser.add_argument('--data', type=Path, action='append', default=[])
    parser.add_argument('--data-dir', type=Path, action='append', default=[])
    parser.add_argument('--embedded-data-dir', type=Path, action='append', default=[])
    parser.add_argument('--qc', type=Path, required=True)
    parser.add_argument('--qc-sha256', required=True)
    parser.add_argument('--depth', choices=DEPTHS, required=True)
    parser.add_argument('--buckets', type=Path, required=True)
    parser.add_argument('--count', type=int, required=True)
    parser.add_argument('--store', type=Path, required=True)
    parser.add_argument('--report', type=Path, required=True)
    parser.add_argument('--input-report', type=Path, action='append', default=[])
    parser.add_argument('--apps', type=int, default=0)
    parser.add_argument('--base-store', type=Path)
    parser.add_argument('--embedded-bucket', action='store_true')
    parser.add_argument('--embedded-store', type=Path)
    args = parser.parse_args()
    if hashlib.sha256(args.qc.read_bytes()).hexdigest() != args.qc_sha256:
        sys.exit(f"{args.qc} is not the IPSW kind's QuartzCore default.metallib ({args.qc_sha256})")
    base_data = args.data + sorted(p for d in args.data_dir if d.is_dir() for p in d.glob('*.metallib'))
    embedded_data = sorted(p for d in args.embedded_data_dir if d.is_dir() for p in d.glob('*.metallib'))
    index, base_store, app_store, embedded_store, embedded_shas = scan_all(
        args.root, args.overlay_root, base_data, embedded_data
    )
    corpus = args.corpus.read_text().splitlines()
    buckets, kept = bucket(
        lines_for(args.depth, corpus, index),
        args.count,
        args.apps,
        embedded_shas=embedded_shas,
        embedded_bucket=args.embedded_bucket,
    )
    args.buckets.mkdir(parents=True, exist_ok=True)
    for i, lines in enumerate(buckets):
        (args.buckets / f'bucket-{i:03d}.log').write_text(''.join(line + '\n' for line in lines))
    args.store.write_text(json.dumps(app_store, indent=0, sort_keys=True) + '\n')
    if args.base_store:
        args.base_store.write_text(json.dumps(base_store, indent=0, sort_keys=True) + '\n')
    if args.embedded_store:
        args.embedded_store.write_text(json.dumps(embedded_store, indent=0, sort_keys=True) + '\n')
    report = {
        'depth': args.depth,
        'libraries': len(index),
        'kernels': sum(1 for fs in index.values() for f in fs if f.type == derive.KERNEL),
        'lines': {f'{tier}.{kind}': n for (tier, kind), n in sorted(kept.items())},
        'buckets': [len(b) - 1 for b in buckets],
        'inputs': [json.loads(path.read_text()) for path in args.input_report],
    }
    args.report.write_text(json.dumps(report, indent=1) + '\n')
    print('plan:', json.dumps(report['lines']))


if __name__ == '__main__':
    main()
