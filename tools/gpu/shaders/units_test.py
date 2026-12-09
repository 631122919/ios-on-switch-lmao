"""Tests for semantic domain routing, Starlark/Python parity, minimal stores, and zero dropped lines."""

import hashlib
import importlib.util
import json
import os
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

from tools.gpu.shaders import plan, units

_PACK_DIR = Path(importlib.util.find_spec('drivers.TegraGM20BMetal.pack.make_pack').origin).parent
sys.path.insert(0, str(_PACK_DIR))
import directbucket  # noqa: E402
import directlink  # noqa: E402
import make_pack  # noqa: E402

PACK_SPEC = units.DomainSpec.from_json(Path(os.environ['PACK_DOMAINS_SPEC']))
SEED_SPEC = units.DomainSpec.from_json(Path(os.environ['SEED_DOMAINS_SPEC']))
STARLARK_PARITY = json.loads(Path(os.environ['DOMAINS_PARITY']).read_text())


class UnitsTest(unittest.TestCase):
    def test_starlark_and_python_classify_root_paths_identically(self):
        self.assertGreater(len(STARLARK_PARITY), 30)
        for path, starlark_domain in STARLARK_PARITY.items():
            with self.subTest(path=path):
                self.assertEqual(units.classify_root_path(path, PACK_SPEC), starlark_domain)
                self.assertEqual(units.classify_root_path(path, SEED_SPEC), starlark_domain)

    def test_renderbox_and_icon_rendering_share_renderbox_domain(self):
        line = (
            'R ok=1 label=custom_effect samples=1 topo=0 ds=260/260 c0=550:15:1:1:5:0:1:5:0'
            ' | v custom_effect_vertex lib=/System/Library/PrivateFrameworks/RenderBox.framework/default.metallib'
            ' | f custom_effect_fragment lib=/System/Library/PrivateFrameworks/RenderBox.framework/default.metallib'
            ' | fp clampToEdges_v1 lib=/System/Library/PrivateFrameworks/IconRendering.framework/default.metallib | '
        )
        pack_unit = units.route_line(line, PACK_SPEC, units.pack_subkey(line))
        seed_unit = units.route_line(line, SEED_SPEC, plan._program(line))
        self.assertTrue(pack_unit.startswith('rb_'), pack_unit)
        self.assertTrue(seed_unit.startswith('rb_'), seed_unit)

    def test_cross_domain_line_routes_to_cross_lib_fallback(self):
        line = (
            'R ok=1 label=- samples=1 topo=0 ds=0/0 c0=80:15:0:1:0:0:1:0:0'
            ' | v v0 lib=/System/Library/PrivateFrameworks/RenderBox.framework/default.metallib'
            ' | f f0 lib=/System/Library/Frameworks/PencilKit.framework/default.metallib | '
        )
        self.assertEqual(units.route_line(line, PACK_SPEC, units.pack_subkey(line)), 'cross_lib')
        self.assertEqual(units.route_line(line, SEED_SPEC, plan._program(line)), 'cross_lib')

    def test_verify_routing_rejects_cross_domain_leakage_and_own_unit(self):
        rb_line = (
            'R ok=1 label=- samples=1 topo=0 ds=0/0 c0=80:15:0:1:0:0:1:0:0'
            ' | v v0 lib=/System/Library/PrivateFrameworks/RenderBox.framework/default.metallib'
            ' | f f0 lib=/System/Library/PrivateFrameworks/RenderBox.framework/default.metallib | '
        )
        ca_line = (
            'R ok=1 label=com.apple.coreanimation.X samples=1 topo=0 ds=0/0 c0=80:15:0:1:0:0:1:0:0 | v v0 | f f0 | '
        )
        with self.assertRaises(ValueError):
            units.verify_routing(rb_line, 'ca_00', PACK_SPEC)
        with self.assertRaises(ValueError):
            units.verify_routing(ca_line, 'rb_00', PACK_SPEC)
        with self.assertRaises(ValueError):
            units.verify_routing(ca_line, 'own', PACK_SPEC)
        with self.assertRaises(ValueError):
            units.verify_routing(rb_line, 'qc_00', SEED_SPEC)
        units.verify_routing(rb_line, 'cross_lib', PACK_SPEC)

    def test_real_corpus_archives_and_app_states_route_with_zero_cross_lib_and_zero_drops(self):
        lines: list[str] = []
        for raw in Path(os.environ['CORPUS_LOG']).read_text().splitlines():
            if raw and raw[0] in 'SRCD':
                lines.append(raw)
        for app_path in os.environ['APP_STATES'].split():
            for raw in Path(app_path).read_text().splitlines():
                if raw.strip():
                    lines.append(raw)
        for arch_path in os.environ['ARCHIVES'].split():
            for row in Path(arch_path).read_text().splitlines():
                parts = row.split('\t')
                if len(parts) >= 5 and parts[3] == 'device':
                    lines.append(parts[4])
        self.assertGreater(len(lines), 5000)

        for spec in (PACK_SPEC, SEED_SPEC):
            routed = 0
            for line in lines:
                subkey = units.pack_subkey(line) if spec.kind == 'pack' else plan._program(line)
                unit = units.route_line(line, spec, subkey)
                self.assertIn(unit, spec.unit_to_domain)
                self.assertNotEqual(unit, 'cross_lib', f'unexpected cross_lib in {spec.kind}: {line[:160]}')
                self.assertNotEqual(unit, 'own')
                routed += 1
            self.assertEqual(routed, len(lines))

    def test_scan_domains_produces_minimal_per_domain_stores_and_reuses_inventory_sha256(self):
        with tempfile.TemporaryDirectory() as tmp:
            base = Path(tmp)
            root = base / 'root'
            overlay = base / 'apps'
            qc_path = root / 'System/Library/Frameworks/QuartzCore.framework/default.metallib'
            rb_path = root / 'System/Library/PrivateFrameworks/RenderBox.framework/default.metallib'
            gess_path = root / 'System/Library/PrivateFrameworks/GESS.framework/mlx.metallib'
            app_path = overlay / 'Applications/SwitchHWTest.app/default.metallib'
            dev_path = base / 'dev.metallib'
            emb_path = base / 'emb.metallib'
            for p, payload in [
                (qc_path, b'qc-bytes'),
                (rb_path, b'rb-bytes'),
                (gess_path, b'gess-bytes'),
                (app_path, b'app-bytes'),
                (dev_path, b'dev-bytes'),
                (emb_path, b'emb-bytes'),
            ]:
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_bytes(payload)

            inv_shas = {
                'System/Library/Frameworks/QuartzCore.framework/default.metallib': '1' * 64,
                'System/Library/PrivateFrameworks/RenderBox.framework/default.metallib': '2' * 64,
                'System/Library/PrivateFrameworks/GESS.framework/mlx.metallib': '3' * 64,
            }
            with mock.patch.object(plan, 'functions', return_value=[]):
                _, stores, root_sha_to_domain, device_shas, emb_shas, app_paths = plan.scan_domains(
                    root, [overlay], [dev_path], [emb_path], SEED_SPEC, inventory_shas=inv_shas
                )
            self.assertEqual(stores['quartzcore'], {'1' * 64: str(qc_path)})
            self.assertEqual(stores['renderbox'], {'2' * 64: str(rb_path)})
            self.assertEqual(stores['gess_mlx'], {'3' * 64: str(gess_path)})
            dev_sha = hashlib.sha256(b'dev-bytes').hexdigest()
            app_sha = hashlib.sha256(b'app-bytes').hexdigest()
            emb_sha = hashlib.sha256(b'emb-bytes').hexdigest()
            self.assertEqual(stores['device_data'], {dev_sha: str(dev_path)})
            self.assertEqual(stores['apps'], {app_sha: str(app_path)})
            self.assertEqual(stores['embedded'], {emb_sha: str(emb_path)})
            self.assertEqual(len(stores['cross_lib']), 6)
            self.assertEqual(root_sha_to_domain['2' * 64], 'renderbox')
            self.assertEqual(device_shas, {dev_sha})
            self.assertEqual(emb_shas, {emb_sha})
            self.assertEqual(app_paths, {'/Applications/SwitchHWTest.app/default.metallib'})

    def test_empty_pack_unit_fast_skips_and_directlink_reads_empty_records_bin(self):
        ca_line = (
            'R ok=1 label=com.apple.coreanimation.X samples=1 topo=0 ds=0/0 c0=80:15:0:1:0:0:1:0:0'
            ' | v std_vert | f fixed_frag | \n'
        )
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            corpus = root / 'corpus.log'
            corpus.write_text(ca_line)
            dirs = make_pack.split_units(
                corpus,
                root / 'work',
                PACK_SPEC.unit_names,
                lambda line: units.route_line(line, PACK_SPEC, units.pack_subkey(line)),
            )
            self.assertEqual(len(dirs), len(PACK_SPEC.unit_names))
            non_empty = [d for d in dirs if (d / 'corpus.log').read_text().strip()]
            self.assertEqual(len(non_empty), 1)
            self.assertTrue(non_empty[0].name.startswith('ca_'))

            empty_dir = next(d for d in dirs if d.name == 'gess_mlx')
            self.assertFalse(directbucket.has_state_lines(empty_dir / 'corpus.log'))
            with mock.patch.object(
                directbucket.subprocess, 'run', side_effect=AssertionError('should skip directpack')
            ):
                msg = directbucket.bucket(root, empty_dir, root / 'qc.metallib', {}, is_own=False)
            self.assertIn('empty unit', msg)
            records_bin = empty_dir / 'records.bin'
            self.assertEqual(records_bin.read_bytes(), b'')
            self.assertEqual(directlink.read_records(str(records_bin)), ([], [], {}, []))


if __name__ == '__main__':
    unittest.main()
