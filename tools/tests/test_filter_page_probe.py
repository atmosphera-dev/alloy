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


class Events:
    """An app whose events are all there."""
    def __init__(self, *events):
        self.events = [dict(name='view', url='http://site/', status=200, **row) for row in events]

    def wait(self, event, name, matches, after):
        for row in self.events[after:]:
            if row['event'] == event and row['name'] == name and matches(row):
                return row
        raise probe.Missing(event)


class OutcomeTest(unittest.TestCase):
    ends, loaded = dict(event='loading', loading=False), dict(event='loaded')
    starts = dict(event='loading', loading=True)

    def outcome(self, *events, **options):
        return probe.outcome(Events(*events), 'view', 'http://site/', 0, **options)

    def test_a_load_is_open_or_blocked(self):
        self.assertEqual(self.outcome(self.starts, self.loaded, self.ends), 'open')
        blocked = dict(event='load-error', error=probe.BLOCKED_BY_CLIENT)
        self.assertEqual(self.outcome(self.starts, blocked, self.loaded, self.ends), 'blocked')

    def test_a_load_that_starts_again_is_not_over(self):
        ended = dict(event='load-error', error=probe.ABORTED)
        self.assertEqual(self.outcome(self.starts, ended, self.ends, self.starts, self.loaded, self.ends), 'open')
        with self.assertRaises(probe.Missing):
            self.outcome(self.starts, ended, self.ends)
        self.assertEqual(self.outcome(self.starts, ended, self.ends, ends=True), 'refused')


class TimesOpenedTest(unittest.TestCase):
    def test_every_reader_counts_once(self):
        with tempfile.NamedTemporaryFile() as file, tempfile.NamedTemporaryFile() as other:
            path = Path(file.name)
            path.write_text('words')
            path.read_text()
            with probe.times_opened(path) as opened:
                self.assertEqual(opened(), 0)
                for _ in range(3):
                    path.read_text()
                Path(other.name).read_text()
                self.assertEqual(opened(), 3)
                path.read_text()
                self.assertEqual(opened(), 4)


class CasesTest(unittest.TestCase):
    def test_every_limited_case_exists(self):
        self.assertLessEqual(set(probe.ONLY), set(probe.CASES))
        for modes in probe.ONLY.values():
            self.assertLessEqual(set(modes), set(probe.MODES))


if __name__ == '__main__':
    unittest.main()
