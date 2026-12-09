#!/usr/bin/env python3
"""iOS 27's translated parts, made by Bazel actions as the user (install/translated.bzl).

    translate.py extract --role ROLE --image MEMBER --pins PINS --driver D --macho-shard NAME=DIR...
                         --macho-index FILE [--dk-out DIR --dsc-shard NAME=DIR... --main-dsc-index FILE]
    translate.py cryptex --image MEMBER --delta DIR --role ROLE --pins PINS --apfs-tool T --out FILE --sha256 FILE
    translate.py updates --delta DIR --role ROLE --pinned UPDATES_JSON [--manifest FILE] --out DIR

`extract` mounts the member's volume (the OS image's System volume by the UUID its pins name) read-only and extracts
its Mach-Os and dyld caches into deterministic shard directories for sandboxed translation actions. `cryptex` makes
the member's translated, sealed cryptex from that delta (cryptex.py) and its sha256. Both attach disk images, so
their actions run unsandboxed. `updates` copies the delta's translations of the files the boot package's pinned update
list names (pretranslate.carried_updates). What they log goes to a file in TMPDIR; a failure prints its end.
"""

import argparse
import json
import os
import subprocess
import sys
import tempfile
import uuid
from pathlib import Path

if __package__ in (None, ''):
    sys.path.insert(0, str(Path(os.path.abspath(__file__)).parents[2]))
from tools.common import hashing
from tools.install import cryptex, delta, disks, host, pretranslate, progress

TAIL_LINES = 40


class FileLog(host.Log):
    """Everything to the file only: Bazel shows an action's output, and a successful one has nothing to say."""

    def __call__(self, *parts: object) -> None:
        self.quiet(*parts)


def _volume(attachment: disks.Attachment, volume_uuid: str | None) -> str:
    if volume_uuid is None:
        if len(attachment.volumes) != 1:
            raise host.HostError(f'expected one APFS volume, got {attachment.volumes}')
        return attachment.volumes[0]
    for volume in attachment.volumes:
        if (host.disk_info(volume) or {}).get('VolumeUUID', '').upper() == volume_uuid.upper():
            return volume
    raise host.HostError(f'no volume {volume_uuid} among {attachment.volumes}')


def make_extract(args: argparse.Namespace, log: host.Log) -> None:
    volume_uuid = None
    if args.role == 'os':
        volume_uuid = json.loads(Path(args.pins).read_text())['volumes']['os_volume_uuid']
    with (
        disks.attached(Path(args.image), log, writable=False) as image,
        disks.mounted(_volume(image, volume_uuid), log, owners=False, read_only=True) as root,
    ):
        if not any(root.iterdir()):
            raise host.HostError(f'{args.role}: the volume mounted at {root} is empty')
        command = [args.driver, 'extract-volume', '--role', args.role, '--volume', str(root)]
        for shard in args.macho_shard:
            command += ['--macho-shard', shard]
        command += ['--macho-index', args.macho_index]
        if args.dk_out:
            command += ['--dk-out', args.dk_out]
        for shard in args.dsc_shard:
            command += ['--dsc-shard', shard]
        if args.main_dsc_index:
            command += ['--main-dsc-index', args.main_dsc_index]
        log.quiet('$', ' '.join(command))
        result = subprocess.run(command, capture_output=True, text=True, check=False)
        log.quiet(result.stdout + result.stderr)
        if result.returncode:
            raise host.HostError(f'extracting {args.role} failed ({result.returncode})')
    index = json.loads(Path(args.macho_index).read_text())
    log(f'{args.role}: {len(index["paths"])} Mach-Os extracted')


def make_cryptex(args: argparse.Namespace, log: host.Log) -> None:
    entries = delta.load(Path(args.delta) / f'{args.role}.manifest.json')
    out = Path(args.out)
    disks.sweep(out.parent, log)
    volume_uuid = uuid.UUID(json.loads(Path(args.pins).read_text())['volumes'][args.role + '_uuid'])
    cryptex.rebuild(cryptex.Job(args.image, entries, out, args.apfs_tool, args.role, volume_uuid), log)
    Path(args.sha256).write_text(hashing.sha256_file(out) + '\n')


def make_updates(args: argparse.Namespace, log: host.Log) -> None:
    pinned = json.loads(Path(args.pinned).read_text())
    manifest = Path(args.manifest) if args.manifest else None
    pretranslate.carried_updates(Path(args.delta), args.role, pinned, Path(args.out), manifest=manifest)
    log(f'{args.role}: {len(pinned)} updates carried')


def arguments(argv: list[str] | None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    commands = parser.add_subparsers(dest='command', required=True)
    e = commands.add_parser('extract')
    e.add_argument('--role', required=True, choices=('os', 'app_cryptex', 'system_cryptex'))
    e.add_argument('--image', required=True)
    e.add_argument('--pins', help="the IPSW's pins (the os role's System volume UUID)")
    e.add_argument('--driver', required=True)
    e.add_argument('--macho-shard', action='append', required=True)
    e.add_argument('--macho-index', required=True)
    e.add_argument('--dk-out')
    e.add_argument('--dsc-shard', action='append', default=[])
    e.add_argument('--main-dsc-index')
    c = commands.add_parser('cryptex')
    c.add_argument('--image', required=True)
    c.add_argument('--delta', required=True)
    c.add_argument('--role', required=True, choices=('app_cryptex', 'system_cryptex'))
    c.add_argument('--pins', required=True, help="the IPSW's pins (the cryptex's volume UUID)")
    c.add_argument('--apfs-tool', required=True)
    c.add_argument('--out', required=True)
    c.add_argument('--sha256', required=True)
    u = commands.add_parser('updates')
    u.add_argument('--delta', required=True)
    u.add_argument('--role', required=True, choices=('os',))
    u.add_argument('--pinned', required=True, help='ipsw/pretranslated/<kind>/<role>.updates.json')
    u.add_argument('--manifest', help='optional manifest path (default: <delta>/<role>.manifest.json)')
    u.add_argument('--out', required=True)
    return parser.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = arguments(argv)
    with tempfile.NamedTemporaryFile('w', prefix='switch-translate-', suffix='.log', delete=False) as f:
        log_path = Path(f.name)
    log = FileLog(log_path)
    progress.SCREEN = progress.Screen(out=log.file, tty=False)
    try:
        with disks.interrupts():
            {'extract': make_extract, 'cryptex': make_cryptex, 'updates': make_updates}[args.command](args, log)
    except (host.HostError, OSError) as error:
        log('FAILED:', error)
        sys.stderr.write(''.join(log_path.read_text().splitlines(keepends=True)[-TAIL_LINES:]))
        return 1
    finally:
        log.file.close()
    log_path.unlink()
    return 0


if __name__ == '__main__':
    sys.exit(main())
