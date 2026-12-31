# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import package_sdk_linux as sdk


class LinuxSdkTest(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory()
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.out = self.root / 'src/out/Release_Alloy'
        self.cef = self.root / 'src/cef'
        self.stage = self.root / 'alloy-0.3.7-beta.1-linux-x64'
        self.stage.mkdir()

    def write(self, path, text='fixture'):
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding='ascii')
        return path

    def test_runtime_copies_only_allowlisted_files_and_all_locales(self):
        for name in ('libcef.so', 'alloy_guest_host', 'alloy_guest_engine',
                     'chrome_sandbox', 'libEGL.so', 'libGLESv2.so', 'libvk_swiftshader.so',
                     'libvulkan.so.1', 'vk_swiftshader_icd.json', 'v8_context_snapshot.bin',
                     'chrome_100_percent.pak', 'chrome_200_percent.pak', 'resources.pak',
                     'brave_100_percent.pak', 'brave_200_percent.pak', 'brave_resources.pak',
                     'icudtl.dat', 'locales/en-US.pak', 'locales/fr.pak', 'locales/ar.pak',
                     'alloy_guest_verify', 'other.bin'):
            self.write(self.out / name)
        (self.out / 'chrome_sandbox').chmod(0o755)
        sdk.stage_runtime(self.out, self.stage)
        self.assertEqual(
            {p.name for p in (self.stage / 'Resources/locales').iterdir()},
            {'en-US.pak', 'fr.pak', 'ar.pak'},
        )
        self.assertTrue((self.stage / 'lib/chrome-sandbox').stat().st_mode & 0o100)
        self.assertTrue((self.stage / 'lib/v8_context_snapshot.bin').is_file())
        self.assertFalse((self.stage / 'lib/snapshot_blob.bin').exists())
        self.assertFalse((self.stage / 'lib/alloy_guest_verify').exists())
        self.assertFalse((self.stage / 'lib/other.bin').exists())
        (self.out / 'v8_context_snapshot.bin').unlink()
        with self.assertRaisesRegex(RuntimeError, 'V8 snapshot'):
            sdk.stage_runtime(self.out, self.stage)

    def test_version_uses_generated_cef_macros_and_checks_pinned_hash(self):
        path = self.stage / 'include'
        self.write(path / 'cef_version.h',
                   '#define CEF_VERSION "160.0.0-HEAD.1+g2ac1e63+chromium-160.1.102.0"\n'
                   '#define CEF_COMMIT_HASH "2ac1e63c992fa2987abb5eb247cd9a2c794cd526"\n'
                   '#define CHROME_VERSION_MAJOR 160\n#define CHROME_VERSION_MINOR 1\n'
                   '#define CHROME_VERSION_BUILD 102\n#define CHROME_VERSION_PATCH 0\n')
        api = path / 'cef_api_versions.h'
        self.write(api, '#if defined(OS_LINUX)\n'
                   '#define CEF_API_HASH_999999 "f38d3d987cdf119e9a46145f495b31474947842d"\n'
                   '#endif\n')
        pins = json.loads((Path(sdk.__file__).resolve().parents[1] / 'pins.json').read_text())
        version = sdk.sdk_version(path, pins)
        self.assertEqual(version['alloy'], '0.3.7-beta.1')
        self.assertEqual(version['chromium'], '160.0.8195.60')
        self.assertEqual(version['cef_commit'], pins['cef']['revision'])
        self.assertEqual(version['cef_version'], '160.0.0-HEAD.1+g2ac1e63+chromium-160.1.102.0')
        self.assertEqual(version['linux_x64_experimental_api_hash'],
                         'f38d3d987cdf119e9a46145f495b31474947842d')
        self.write(api, api.read_text().replace(sdk.SDK_API_HASH, '0' * 40))
        with self.assertRaisesRegex(RuntimeError, 'experimental API hash'):
            sdk.sdk_version(path, pins)

    def test_staged_content_rejects_verify_assets_and_excluded_headers(self):
        for name, forbidden in (
                ('lib/another_verify', 'lib/another_verify'),
                ('lib/alloy_guard_unittests', 'lib/alloy_guard_unittests'),
                ('lib/cefclient', 'lib/cefclient'),
                ('tools/testdata/example.pak', 'tools'),
                ('include/test/cef_test_helpers.h', 'include/test'),
                ('include/cef_media_router.h', 'include/cef_media_router.h'),
                ('include/capi/cef_urlrequest_capi.h', 'include/capi/cef_urlrequest_capi.h'),
                ('include/capi/cef_server_handler_capi_versions.h',
                 'include/capi/cef_server_handler_capi_versions.h')):
            with self.subTest(name=name):
                path = self.write(self.stage / name)
                with self.assertRaisesRegex(RuntimeError, forbidden):
                    sdk.check_staged_paths(self.stage)
                path.unlink()
                for parent in path.parents:
                    if parent == self.stage or any(parent.iterdir()):
                        break
                    parent.rmdir()
        self.write(self.stage / 'include/cef_trace.h')
        sdk.check_staged_paths(self.stage)
        test_binary = self.stage / 'not-marked-executable'
        test_binary.write_bytes(b'\x7fELF')
        with self.assertRaisesRegex(RuntimeError, test_binary.name):
            sdk.check_staged_paths(self.stage)

    def test_cef_inventory_reads_only_requested_manifest_lists(self):
        self.write(self.cef / 'cef_paths.gypi', repr({'variables': {
            'autogen_cpp_includes': ['include/cef_app.h'],
            'autogen_capi_includes': ['include/capi/cef_app_capi.h'],
            'mac_only': ['include/cef_application_mac.h'],
        }}))
        inventory = sdk.cef_inventory(self.cef, {
            'cef_paths.gypi': ('autogen_cpp_includes', 'autogen_capi_includes'),
        }, 'include')
        self.assertEqual(inventory, [Path('include/capi/cef_app_capi.h'), Path('include/cef_app.h')])

    def test_public_and_private_wrapper_headers_are_kept_separate(self):
        public = [
            'include/alloy/alloy_example.h',
            'include/capi/alloy/alloy_example_capi.h',
        ]
        private = 'include/capi/test/cef_test_helpers_capi.h'
        wrapper_source = 'libcef_dll/wrapper/libcef_dll_wrapper.cc'
        auto = {
            'autogen_cpp_includes': public[:1],
            'autogen_capi_includes': [public[1], private],
            'autogen_client_side': [wrapper_source],
        }
        self.write(self.cef / 'cef_paths.gypi', repr({'variables': auto}))
        manually_listed = dict.fromkeys(
            (*sdk.SDK_HEADER_LISTS['cef_paths2.gypi'], *sdk.WRAPPER_LISTS['cef_paths2.gypi']), [])
        manually_listed['includes_common'] = ['include/base/internal/cef_dom_key_data.inc']
        self.write(self.cef / 'cef_paths2.gypi', repr({'variables': manually_listed}))
        navigation = 'include/internal/alloy_guest_navigation_types.h'
        for path in (*public, private, wrapper_source, navigation,
                     'include/capi/alloy/alloy_example_capi_versions.h'):
            self.write(self.cef / path)
        for name in sdk.SDK_BUILD_HEADERS:
            self.write(self.out / 'gen/cef/include' / name)
        forwarded = {'cef_net_error_list.h': 'net/base/net_error_list.h', 'cef_dom_key_data.inc': 'ui/dom_key_data.inc'}
        for name, source in forwarded.items():
            self.write(self.cef / 'include/base/internal' / name, f'// Comment.\n\n#include "{source}"\n')
            self.write(self.cef.parent / source, f'content of {source}\n')
        template = self.write(self.root / 'CMakeLists.txt.in', '@ALLOY_WRAPPER_SOURCES@\n')
        sdk.stage_sdk_headers(self.out, self.stage)
        sdk.stage_wrapper(self.cef, self.stage, template)
        for path in (*public, navigation, wrapper_source):
            self.assertTrue((self.stage / path).is_file(), path)
        self.assertFalse((self.stage / private).exists())
        self.assertTrue((self.stage / 'libcef_dll/private' / private).is_file())
        self.assertFalse((self.stage / 'include/capi/alloy/alloy_example_capi_versions.h').exists())
        for name, source in forwarded.items():
            self.assertEqual((self.stage / 'include/base/internal' / name).read_text(),
                             f'content of {source}\n')
        self.assertIn(wrapper_source, (self.stage / 'CMakeLists.txt').read_text())

    def test_only_files_that_just_forward_to_chromium_are_replaced(self):
        self.assertEqual(sdk.forwarded_header('// Why.\n\n#include "net/a.h"\n'), 'net/a.h')
        for kept in ('', '#include "include/base/a.h"\n', '#include <map>\n',
                     '#include "net/a.h"\nint x;\n', '#define A\n'):
            self.assertIsNone(sdk.forwarded_header(kept), kept)

    def test_dynamic_export_scan_rejects_a_real_excluded_export(self):
        lib = self.stage / 'lib/libcef.so'
        lib.parent.mkdir()
        direct_export = 'void cef_api_hash(void) {}\n'
        for extra in ('', 'void cef_begin_tracing(void) {}\n'):
            source = self.write(self.root / 'lib.c', direct_export + extra)
            subprocess.run(['cc', '-shared', '-fPIC', source, '-o', lib], check=True)
            if extra:
                with self.assertRaisesRegex(RuntimeError, 'cef_begin_tracing'):
                    sdk.check_exports(lib)
            else:
                sdk.check_exports(lib)

    def test_archive_contains_named_tree_and_matches_its_checksum(self):
        self.write(self.stage / 'README.md', 'SDK file\n')
        archive = self.root / f'{self.stage.name}.tar.zst'
        sdk.write_archive(self.stage, archive)
        listing = subprocess.check_output(['tar', '-I', 'zstd', '-tf', archive], text=True)
        self.assertIn(f'{self.stage.name}/README.md', listing.splitlines())
        subprocess.run(['sha256sum', '-c', archive.name + '.sha256'], cwd=self.root, check=True)

    def test_archive_refuses_to_overwrite_existing_output(self):
        self.write(self.stage / 'README.md', 'SDK file\n')
        archive = self.write(self.root / f'{self.stage.name}.tar.zst', 'existing result')
        with self.assertRaises(FileExistsError):
            sdk.write_archive(self.stage, archive)
        self.assertEqual(archive.read_text(), 'existing result')
        self.assertFalse(archive.with_suffix('.zst.sha256').exists())


if __name__ == '__main__':
    unittest.main()
