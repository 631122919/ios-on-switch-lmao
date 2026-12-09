"""Shared Mach-O, edit-table, trust-cache and dyld-cache helpers for pretranslate_tree and its staged actions."""

import hashlib
import json
import os
import re
import struct
import subprocess
from collections.abc import Iterable
from pathlib import Path

from tools.common import hashing

MAIN_CACHE_DIR = 'System/Library/Caches/com.apple.dyld'
DRIVERKIT_CACHE_DIR = 'System/DriverKit/System/Library/dyld'
# Each cache directory and the name its plan takes after the role's.
CACHES = {MAIN_CACHE_DIR: '', DRIVERKIT_CACHE_DIR: '.driverkit'}
MACHO_MAGIC = (b'\xcf\xfa\xed\xfe', b'\xca\xfe\xba\xbe', b'\xca\xfe\xba\xbf')  # thin 64, fat BE, fat64 BE


def key_sha256(path: Path) -> str | None:
    try:
        return hashing.sha256_file(path)
    except OSError:
        return None


def is_macho(path: Path) -> bool:
    try:
        with open(path, 'rb') as f:
            return f.read(4) in MACHO_MAGIC
    except OSError:
        return False


def apple_trust_entries(paths: Iterable[str]) -> dict[str, tuple[int, int]]:
    """Cdhash (hex) -> (flags, category) from Apple's trust cache IM4Ps (version-2 modules)."""
    out = {}
    for p in paths:
        data = Path(p).read_bytes()
        payload = _im4p_payload(data)
        version = struct.unpack_from('<I', payload)[0]
        count = struct.unpack_from('<I', payload, 20)[0]
        stride = 24 if version == 2 else 22
        for i in range(count):
            e = payload[24 + stride * i : 24 + stride * (i + 1)]
            out[e[:20].hex()] = (e[21], e[22] if version == 2 else 0)
    return out


def _im4p_payload(data: bytes) -> bytes:
    def tlv(at: int) -> tuple[int, int, int]:
        tag, length = data[at], data[at + 1]
        at += 2
        if length & 0x80:
            n = length & 0x7F
            length = int.from_bytes(data[at : at + n], 'big')
            at += n
        return tag, at, length

    _, at, length = tlv(0)
    end = at + length
    fields = []
    while at < end:
        tag, start, length = tlv(at)
        fields.append((tag, data[start : start + length]))
        at = start + length
    return next(v for t, v in fields[1:] if t == 0x04)


def run_tool(tool: str, *args: str) -> str:
    return subprocess.run([tool, *args], capture_output=True, text=True, check=True).stdout


def _parse_edit_entry(path: Path, target: str, entry: dict) -> dict:
    fileoff = entry['fileoff']
    if isinstance(fileoff, bool) or not isinstance(fileoff, (int, str)):
        raise ValueError(f'{path}: {target}: invalid fileoff {fileoff!r}')
    off = fileoff if isinstance(fileoff, int) else int(fileoff.strip(), 0)
    if off < 0:
        raise ValueError(f'{path}: {target}: negative fileoff {fileoff!r}')
    at = entry.get('at', 0)
    if isinstance(at, bool) or not isinstance(at, int):
        raise ValueError(f'{path}: {target}: invalid at {at!r}')
    stock = entry['stock']
    patched = entry.get('patched', '')
    if (
        not isinstance(stock, str)
        or not stock
        or len(stock) % 2
        or not re.fullmatch(r'[0-9a-fA-F]+', stock)
        or not isinstance(patched, str)
        or len(patched) % 2
        or not re.fullmatch(r'[0-9a-fA-F]*', patched)
    ):
        raise ValueError(f'{path}: {target}: invalid hex bytes')
    if at < 0 or at + len(patched) // 2 > len(stock) // 2:
        raise ValueError(f'{path}: {target}: patch range exceeds stock length')
    return {'fileoff': hex(off), 'stock': stock.lower(), 'at': at, 'patched': patched.lower()}


def load_edits(path: Path | None) -> dict[str, list[dict]]:
    """Read an optional checked byte-edit table ({files: {path: [{fileoff, stock, at, patched}]}})."""
    if path is None:
        return {}
    data = json.loads(path.read_text())
    files_map = data.get('files', {})
    if not isinstance(files_map, dict):
        raise ValueError(f'{path}: files must be an object')
    out: dict[str, list[dict]] = {}
    for target, entries in files_map.items():
        if not isinstance(target, str) or not target.startswith('/') or not isinstance(entries, list) or not entries:
            raise ValueError(f'{path}: invalid edit entry for {target!r}')
        out[target] = [_parse_edit_entry(path, target, entry) for entry in entries]
    return out


def edit_args(edits: list[dict]) -> list[str]:
    args: list[str] = []
    for e in edits:
        args.extend(['-e', f'{e["fileoff"]}:{e["stock"]}:{e["at"]}:{e["patched"]}'])
    return args


def pretranslate_file(tool: str, src: Path, out_path: Path, report_path: Path, edits: list[dict] = ()) -> dict:
    out_path.parent.mkdir(parents=True, exist_ok=True)
    run_tool(tool, 'pretranslate', '-r', str(report_path), *edit_args(list(edits)), str(src), str(out_path))
    return json.loads(report_path.read_text())


def external_pairs(paths: Iterable[str]) -> list[tuple[str, str]]:
    pairs = []
    for p in paths:
        for line in Path(p).read_text().splitlines():
            old, new = line.split()
            pairs.append((old, new))
    return pairs


def find_machos(volume: Path, caches: list[Path]) -> list[Path]:
    machos = []
    for root, _, names in os.walk(volume):
        if any(os.path.abspath(root).startswith(os.path.abspath(cache)) for cache in caches):
            continue
        for name in names:
            p = Path(root) / name
            if not p.is_symlink() and is_macho(p):
                machos.append(p)
    return machos


def subcache_suffixes(main_cache: Path) -> list[str]:
    with open(main_cache, 'rb') as f:
        f.seek(0x188)
        off, count = struct.unpack('<II', f.read(8))
        if not count:
            return []
        f.seek(off)
        table = f.read(56 * count)
    return [table[56 * i + 24 : 56 * i + 56].split(b'\0')[0].decode() for i in range(count)]


def cache_sources(cache: Path) -> list[Path]:
    main_cache = cache / 'dyld_shared_cache_arm64e'
    suffixes = subcache_suffixes(main_cache)
    names = ['dyld_shared_cache_arm64e'] + [f'dyld_shared_cache_arm64e{s}' for s in suffixes]
    return [cache / n for n in names if not n.endswith(('.symbols', '.atlas')) and (cache / n).exists()]


def cache_cdhash_in(src: Path) -> str:
    # dsc-apply reports the new cdhash; the original is read directly for the trust-category lookup.
    with open(src, 'rb') as f:
        f.seek(0x28)
        sig_off, sig_size = struct.unpack('<QQ', f.read(16))
        f.seek(sig_off)
        sig = f.read(sig_size) if sig_size else f.read()
    cd = sig.index(b'\xfa\xde\x0c\x02')
    length = struct.unpack_from('>I', sig, cd + 4)[0]
    return hashlib.sha256(sig[cd : cd + length]).digest()[:20].hex()


def tool_version(tool: str) -> str:
    return hashlib.sha256(Path(tool).read_bytes()).hexdigest()[:16]


def partition_contiguous[T](items: list[T], num_shards: int) -> list[list[T]]:
    if num_shards < 1:
        raise ValueError(f'num_shards must be >= 1, got {num_shards}')
    base, rem = divmod(len(items), num_shards)
    out: list[list[T]] = []
    pos = 0
    for i in range(num_shards):
        size = base + (1 if i < rem else 0)
        out.append(items[pos : pos + size])
        pos += size
    return out


def path_sort_key(vol_path: str) -> Path:
    # Matches sorted(Path) over volume paths (component-wise comparison, not raw '/' vs '-' string order).
    return Path(vol_path.lstrip('/'))
