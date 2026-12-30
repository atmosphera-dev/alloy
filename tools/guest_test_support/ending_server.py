# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""A fixture server that is really over when it is closed."""
import http.server
import socket
import threading
import time


class EndingServer(http.server.ThreadingHTTPServer):
    """After server_close() no request changes what the server collected.

    Requests that have arrived are answered first. A connection that waits for another
    request ends at once, and a handler that hangs is left behind after END_SECONDS."""

    daemon_threads = True
    END_SECONDS = 10

    def __init__(self, *args, **kwargs):
        self.handling = {}
        self.handling_lock = threading.Lock()
        super().__init__(*args, **kwargs)

    def process_request(self, request, client_address):
        thread = threading.Thread(target=self.process_request_thread, args=(request, client_address), daemon=True)
        with self.handling_lock:
            self.handling[thread] = request
        thread.start()

    def process_request_thread(self, request, client_address):
        try:
            super().process_request_thread(request, client_address)
        finally:
            with self.handling_lock:
                del self.handling[threading.current_thread()]

    def server_close(self):
        super().server_close()
        with self.handling_lock:
            handling = dict(self.handling)
        for connection in handling.values():
            try:
                # Only the direction of the requests, and below TLS, so that answers still go out.
                socket.socket.shutdown(connection, socket.SHUT_RD)
            except OSError:
                pass
        deadline = time.monotonic() + self.END_SECONDS
        for thread in handling:
            thread.join(max(0, deadline - time.monotonic()))
