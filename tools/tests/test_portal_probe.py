# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import portal_probe


class ForbiddenCallsTest(unittest.TestCase):
    def test_network_portals_are_found_and_others_are_not(self):
        allowed = ('method call time=1 sender=:1.2 -> destination=org.freedesktop.portal.Desktop '
                   'serial=3 path=/org/freedesktop/portal/desktop; '
                   'interface=org.freedesktop.portal.Settings; member=Read')
        proxy = allowed.replace('portal.Settings; member=Read', 'portal.ProxyResolver; member=Lookup')
        monitor = '   string "org.freedesktop.portal.NetworkMonitor"'
        self.assertEqual([proxy, monitor.strip()],
                         portal_probe.forbidden_calls('\n'.join([allowed, proxy, monitor])))


if __name__ == '__main__':
    unittest.main()
