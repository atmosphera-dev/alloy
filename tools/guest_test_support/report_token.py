# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Tell the reports of a probe's own page from those of another page or of an earlier run."""
from contextlib import contextmanager
import hmac
import secrets
import threading

from guest_test_support.ending_server import EndingServer


class ReportToken:
    """A secret of one run. The page sends it along with each report that decides a result.

    It keeps out reports of another page and of an earlier run, not a local process that reads
    the page first: these servers listen on the loopback of a test machine only."""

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

    @contextmanager
    def serving(self, handler):
        """A server for `handler`. It counts the refused reports once the last request has ended."""
        with EndingServer(('127.0.0.1', 0), handler) as server:
            threading.Thread(target=server.serve_forever, daemon=True).start()
            try:
                yield server
            finally:
                server.shutdown()
        self.check()

    def check(self):
        """Something else reported during this run, so its result says nothing."""
        assert not self.refused, f'{self.refused} report(s) without the token of this run'
