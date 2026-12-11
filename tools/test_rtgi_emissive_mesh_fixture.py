#!/usr/bin/env python3
"""CPU-only fixture contracts, not Metal/backend acceptance."""
import base64
import copy
import hashlib
import json
from pathlib import Path
import struct
import tempfile
import unittest

import rtgi_emissive_mesh_fixture as fixture

SOURCE = Path(__file__).resolve().parents[1] / 'tests/assets/emitter_room/emitter_room.gltf'


def positions(scene, mesh):
    a = scene['accessors'][scene['meshes'][mesh]['primitives'][0]['attributes']['POSITION']]
    v = scene['bufferViews'][a['bufferView']]
    raw = base64.b64decode(scene['buffers'][0]['uri'].split(',', 1)[1])
    offset = a.get('byteOffset', 0) + v.get('byteOffset', 0)
    return list(struct.iter_unpack('<3f', raw[offset:offset + 12*a['count']]))


class FixtureContracts(unittest.TestCase):
    def setUp(self):
        self.before = hashlib.sha256(SOURCE.read_bytes()).hexdigest()
        self.scenes, self.audit = fixture.fixtures(SOURCE)

    def tearDown(self):
        self.assertEqual(hashlib.sha256(SOURCE.read_bytes()).hexdigest(), self.before)

    def test_separate_nodes_and_primitives(self):
        a = self.scenes['A']
        self.assertEqual(len(a['meshes']), 2)
        self.assertEqual(a['scenes'][0]['nodes'], [0, 1])
        self.assertEqual([m['primitives'][0]['material'] for m in a['meshes']], [0, 1])
        self.assertEqual(self.audit['panel_triangles'], 128)
        self.assertEqual(a['nodes'][1]['name'], 'MovableEmissivePanel')

    def test_only_emitter_moves(self):
        b = copy.deepcopy(self.scenes['B'])
        self.assertEqual(b['nodes'][1].pop('translation'), [2, 0, 0])
        self.assertEqual(b, self.scenes['A'])

    def test_only_emission_turns_off(self):
        off = copy.deepcopy(self.scenes['off'])
        self.assertEqual(off['materials'][1]['emissiveFactor'], [0, 0, 0])
        off['materials'][1]['emissiveFactor'] = self.scenes['B']['materials'][1]['emissiveFactor']
        self.assertEqual(off, self.scenes['B'])

    def test_baked_b_same_world_positions_and_unmoved_room(self):
        a, b = self.scenes['A'], self.scenes['B-baked']
        self.assertEqual(positions(a, 0), positions(b, 0))
        expected = [struct.unpack('<3f', struct.pack('<3f', p[0]+2, p[1], p[2])) for p in positions(a, 1)]
        self.assertEqual(expected, positions(b, 1))
        self.assertNotIn('translation', b['nodes'][1])
        self.assertTrue(self.audit['B_node_and_B_baked_float32_world_positions_equal'])

    def test_no_analytic_light_substitute(self):
        for scene in self.scenes.values():
            self.assertNotIn('KHR_lights_punctual', scene.get('extensions', {}))
            self.assertNotIn('KHR_lights_punctual', scene.get('extensionsUsed', []))

    def test_private_output_and_reuse_rejected(self):
        with tempfile.TemporaryDirectory(prefix='mesh-fixture-', dir='/tmp') as d:
            p = Path(d)/'fresh'
            m = fixture.generate(SOURCE, p)
            self.assertEqual(m['status'], 'CPU_FIXTURE_ONLY')
            self.assertEqual(len(m['variants']), 4)
            for name in ['run.txt', 'captures.txt', 'metrics.json']:
                self.assertTrue((p/name).is_file())
            before = (p/'metrics.json').read_bytes()
            with self.assertRaises(FileExistsError):
                fixture.generate(SOURCE, p)
            self.assertEqual((p/'metrics.json').read_bytes(), before)

    def test_non_tmp_output_rejected(self):
        with self.assertRaises(ValueError):
            fixture.generate(SOURCE, SOURCE.parent/'must-not-write')

    def test_wrong_scene_rejected_before_generation(self):
        with tempfile.TemporaryDirectory(prefix='mesh-fixture-', dir='/tmp') as d:
            p = Path(d)/'bad.gltf'
            m = json.loads(SOURCE.read_text())
            m['nodes'].append({'mesh': 0})
            p.write_text(json.dumps(m))
            with self.assertRaises(ValueError):
                fixture.generate(p, Path(d)/'output')
            self.assertFalse((Path(d)/'output').exists())


if __name__ == '__main__':
    unittest.main()
