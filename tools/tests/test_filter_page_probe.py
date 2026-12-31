# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
import hashlib
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import filter_page_probe as probe


def snapshot(identity=b'i' * probe.IDENTITY, engine=b'engine'):
    return probe.MAGIC + identity + hashlib.sha256(engine).digest() + engine


class SnapshotTest(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)
        self.cache = self.root / 'app/regular/adblock_cache'
        self.cache.mkdir(parents=True)
        self.files = [self.cache / f'engine{number}.snapshot' for number in (0, 1)]

    def write(self):
        for path in self.files:
            path.write_bytes(snapshot())

    def test_only_a_whole_snapshot_has_an_identity(self):
        body = snapshot()
        self.assertEqual(probe.snapshot_identity(body), b'i' * probe.IDENTITY)
        for other in (b'', body[:-1], body + b'x', b'x' + body[1:], body[:len(probe.MAGIC) + probe.IDENTITY]):
            self.assertIsNone(probe.snapshot_identity(other))

    def test_both_engines_must_be_stored(self):
        self.assertFalse(probe.compiled(self.root))
        self.files[0].write_bytes(snapshot())
        self.assertFalse(probe.compiled(self.root))
        self.write()
        self.assertTrue(probe.compiled(self.root))
        (self.cache / 'engine0.dat').write_bytes(b'old')
        self.assertEqual(sorted(probe.snapshots(self.root)), self.files)

    def test_a_file_that_was_written_again_is_another_one(self):
        self.write()
        before = probe.snapshots(self.root)
        self.assertEqual(probe.snapshots(self.root), before)
        again = self.cache / 'new'
        again.write_bytes(snapshot())
        again.replace(self.files[0])
        self.assertNotEqual(probe.snapshots(self.root), before)

    def test_every_damage_is_one(self):
        self.write()
        identities = {path: b'i' * probe.IDENTITY for path in self.files}
        for name, damage in probe.DAMAGED.items():
            with self.subTest(name):
                self.write()
                self.assertTrue(probe.compiled(self.root, identities))
                for path in self.files:
                    damage(path)
                self.assertFalse(probe.compiled(self.root, identities))


class CasesTest(unittest.TestCase):
    def test_every_limited_case_exists(self):
        self.assertLessEqual(set(probe.ONLY), set(probe.CASES))
        for modes in probe.ONLY.values():
            self.assertLessEqual(set(modes), set(probe.MODES))


if __name__ == '__main__':
    unittest.main()
