# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import profile_site_data as site_data

HTTP, HTTPS = 'http://alpha.test:1/', 'https://alpha.test:2/'


class SiteDataTest(unittest.TestCase):
    def test_kinds_apply_where_a_page_can_hold_them(self):
        self.assertFalse(site_data.applies('partitioned', HTTP))
        self.assertTrue(site_data.applies('partitioned', HTTPS))
        self.assertFalse(site_data.applies('domain', HTTPS))
        self.assertTrue(site_data.applies('domain', 'http://shop.epsilon.test:1/'))
        self.assertFalse(site_data.applies('bucket', HTTP))
        self.assertFalse(site_data.applies('serviceworker', HTTP))
        self.assertTrue(site_data.applies('worker', HTTP))
        for secure in (HTTPS, 'http://localhost:1/', 'http://127.0.0.1:1/'):
            self.assertTrue(site_data.applies('bucket', secure))

    def test_only_kept_kinds_are_expected_after_a_close(self):
        with mock.patch.object(site_data, 'KEPT', ('cookie',)):
            wanted = site_data.kept({HTTP:'value'})[HTTP]
        self.assertEqual('value', wanted['cookie'])
        self.assertIsNone(wanted['local'])

    def test_only_local_storage_has_a_last_word(self):
        with mock.patch.object(site_data, 'KEPT', ('cookie', 'local')):
            wanted = site_data.kept(site_data.last({HTTP:'value'}))[HTTP]
        self.assertEqual(('value', 'sdmark_last_http_alpha.test', None), (wanted['cookie'], wanted['local'], wanted['idb']))

    def test_lost_and_unexpected_values_both_fail(self):
        found = {HTTP:{kind:None for kind in site_data.KINDS} | {'local':'value'}}
        with mock.patch.object(site_data, 'KEPT', ('cookie',)):
            results = site_data.compare(1, 'case', site_data.kept({HTTP:'value'}), found, ('cookie', 'local', 'idb'))
        self.assertEqual({'cookie':False, 'local':False, 'idb':True}, {r['kind']:r['ok'] for r in results})

    def test_a_bucket_is_expected_under_its_own_name(self):
        url = 'https://shop.epsilon.test:2/'
        found = {url:{'bucket':'sdmark_bucket_https_shop.epsilon.test'}}
        self.assertTrue(site_data.compare(1, 'case', {url:'value'}, found, ('bucket',))[0]['ok'])
        self.assertFalse(site_data.compare(1, 'case', {url:None}, found, ('bucket',))[0]['ok'])

    def test_plaintext_is_found_in_names_wide_text_and_native_files(self):
        with tempfile.TemporaryDirectory() as root:
            root = Path(root)
            (root/'clean').write_bytes(b'\x00\x01')
            self.assertEqual([], site_data.plaintext_matches(root, ['sdmark']))
            (root/'wide').write_bytes('xSDMARKx'.encode('utf-16-le'))
            (root/'sdmark-name').write_bytes(b'')
            (root/'database').write_bytes(site_data.SQLITE_MAGIC+b'rest')
            (root/'table').write_bytes(b'rest'+site_data.LEVELDB_TABLE_MAGIC)
            self.assertEqual({'wide', 'sdmark-name', 'database', 'table'},
                             {match['file'] for match in site_data.plaintext_matches(root, ['sdmark'])})

    def test_summary_counts_each_case(self):
        rows = [dict(row=1, case='c', kind='k', ok=ok) for ok in (True, False)]
        self.assertEqual([dict(row=1, case='c', kind='k', passed=1, total=2)], site_data.summarize(rows))


if __name__ == '__main__':
    unittest.main()
