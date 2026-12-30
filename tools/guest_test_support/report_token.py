# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Tell the reports of a probe's own page from those of any other local process."""
import hmac
import secrets


class ReportToken:
    """A secret of one run. The page sends it along with each report that decides a result."""

    PLACEHOLDER = b'__ALLOY_REPORT_TOKEN__'

    def __init__(self):
        self.value = secrets.token_urlsafe(24)
        self.refused = 0

    def page(self, body):
        """The page as it is served, with the secret in it."""
        assert self.PLACEHOLDER in body, 'this page does not take a report token'
        return body.replace(self.PLACEHOLDER, self.value.encode())

    def admit(self, handler, sent):
        """Answer 403 to a request whose secret is missing or wrong, and remember that."""
        if hmac.compare_digest(sent.encode(), self.value.encode()):
            return True
        self.refused += 1
        handler.send_error(403)
        return False

    def check(self):
        """Something else reported during this run, so its result says nothing."""
        assert not self.refused, f'{self.refused} report(s) without the token of this run'
