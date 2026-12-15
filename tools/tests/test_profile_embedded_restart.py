# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from guest_lock_probe import inventory
import profile_embedded_restart as restart


class GuestRestartInventoryTest(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        root = Path(temporary.name)
        self.home = root / 'home'
        self.home.mkdir()
        self.receipt = root / 'inventory.json'
        self.baseline = inventory([self.home])
        observer = patch.object(restart, 'root_inventory', inventory)
        observer.start()
        self.addCleanup(observer.stop)

    def check_inventory(self):
        restart.check_guest_inventory([self.home], self.baseline, self.receipt)

    def reject_write(self, relative):
        path = self.home / relative
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(b'a disk write with no browser state marker')
        with self.assertRaises(AssertionError) as failure:
            self.check_inventory()
        self.assertIn(str(path), str(failure.exception))
        self.assertTrue(self.receipt.is_file(), 'Keep the failed observation')

    def test_unchanged_defaults_pass(self):
        self.check_inventory()

    def test_unexpected_file_fails(self):
        self.reject_write('.config/Alloy/Unexpected')

    def test_fontconfig_cache_fails(self):
        self.reject_write('.cache/fontconfig/fixture.cache-8')

    def test_dconf_runtime_file_fails(self):
        self.reject_write('.cache/dconf/user')
