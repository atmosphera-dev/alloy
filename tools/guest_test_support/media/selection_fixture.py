# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Clipboard fault injection for one test app on a private Sway socket."""
import array
from contextlib import ExitStack
import os
import select
import socket
import struct
import threading

from .input_wayland import wire


class SelectionFixture:
    def __init__(self, upstream, mode):
        self.upstream = upstream
        self.path = upstream.with_name('selection-fixture')
        self.mode = mode
        self.stop = threading.Event()
        self.closing = threading.Event()
        self.release = threading.Event()
        self.registry = set()
        self.manager = set()
        self.devices = set()
        self.selection = None
        self.callback = None
        self.held = []
        self.received = []
        self.failure = None

    def __enter__(self):
        self.listener = socket.socket(socket.AF_UNIX)
        self.listener.bind(str(self.path))
        self.listener.listen(1)
        self.listener.settimeout(.2)
        self.thread = threading.Thread(target=self.run, daemon=True)
        self.thread.start()
        return self

    def __exit__(self, kind, *_):
        self.stop.set()
        self.thread.join(6)
        self.listener.close()
        self.path.unlink()
        if kind is None:
            assert not self.thread.is_alive()
            if self.failure:
                raise self.failure

    def run(self):
        try:
            with ExitStack() as stack:
                while not self.stop.is_set():
                    try:
                        downstream, _ = self.listener.accept()
                        stack.enter_context(downstream)
                        break
                    except TimeoutError:
                        continue
                else:
                    return
                upstream = stack.enter_context(socket.socket(socket.AF_UNIX))
                upstream.settimeout(5)
                downstream.settimeout(5)
                upstream.connect(str(self.upstream))
                buffers = {peer: bytearray() for peer in (upstream, downstream)}
                rights = {peer: array.array('i') for peer in buffers}
                for fds in rights.values():
                    stack.callback(self.close_rights, fds)
                while not self.stop.is_set():
                    self.release_publication(downstream)
                    ready, _, _ = select.select(list(buffers), [], [], .1)
                    for peer in ready:
                        # Neither modified message carries descriptors. Forward
                        # all rights in wire order, even across partial frames.
                        word = array.array('i').itemsize
                        data, ancillary, flags, _ = peer.recvmsg(65536, socket.CMSG_SPACE(64 * word))
                        fds = rights[peer]
                        for level, name, value in ancillary:
                            assert (level, name) == (socket.SOL_SOCKET, socket.SCM_RIGHTS)
                            fds.frombytes(value[:len(value) - len(value) % word])
                        assert not flags & socket.MSG_CTRUNC
                        if not data:
                            return
                        dest = downstream if peer == upstream else upstream
                        buffer = buffers[peer]
                        buffer.extend(data)
                        result = bytearray()
                        while len(buffer) >= 8:
                            object_id, header = struct.unpack_from('=II', buffer)
                            size = header >> 16
                            assert size >= 8 and size % 4 == 0
                            if len(buffer) < size:
                                break
                            message = bytes(buffer[:size])
                            del buffer[:size]
                            result.extend(self.filter(peer == downstream, object_id,
                                                      header & 65535, message, downstream))
                        if fds and result:
                            sent = dest.sendmsg([result], [(socket.SOL_SOCKET, socket.SCM_RIGHTS, fds)])
                            self.close_rights(fds)
                            del result[:sent]
                        if result:
                            dest.sendall(result)
        except Exception as exc:
            if self.closing.is_set() and isinstance(exc, (ConnectionResetError, BrokenPipeError)):
                return
            self.failure = exc

    def release_publication(self, downstream):
        if not self.release.is_set():
            return
        for message in self.held:
            downstream.sendall(message)
        self.held.clear()
        if self.mode in ('cancel-before-commit', 'cancel-after-commit') and self.callback and \
                'publish-sync-done' in self.received and 'cancelled' not in self.received:
            downstream.sendall(wire(self.selection, (8 << 16) | 2))
            self.received.append('cancelled')

    @staticmethod
    def close_rights(fds):
        for fd in fds:
            os.close(fd)
        del fds[:]

    def filter(self, request, object_id, opcode, message, downstream):
        def arg(offset=8):
            return struct.unpack_from('=I', message, offset)[0]

        manager = b'wl_data_device_manager\0'
        if request:
            if object_id == 1 and opcode == 1:
                self.registry.add(arg())
            elif object_id in self.registry and opcode == 0 and message[16:].startswith(manager):
                self.manager.add(arg(len(message) - 4))
            elif object_id in self.manager and opcode == 1:
                self.devices.add(arg())
            elif object_id in self.devices and opcode == 1 and arg():
                assert self.selection is None, 'Expected one clipboard write'
                self.selection = arg()
                self.received.append('set-selection')
                if self.mode == 'cancel':
                    # Reject the source and send cancelled before any later sync.
                    downstream.sendall(wire(self.selection, (8 << 16) | 2))
                    self.received.append('cancelled')
                if self.mode != 'retire':
                    return b''
            elif object_id == 1 and opcode == 0 and self.selection and not self.callback:
                self.callback = arg()
                self.received.append('publish-sync')
        elif object_id in self.registry and opcode == 0 and message[16:].startswith(manager):
            if self.mode == 'missing-device':
                self.received.append('data-device-manager-omitted')
                return b''
        elif self.mode == 'retire' and object_id == self.selection and opcode == 1:
            self.received.append('source-send')
        elif self.callback and (object_id == self.callback and opcode == 0 or
                                object_id == 1 and opcode == 1 and arg() == self.callback):
            if object_id == self.callback:
                self.received.append('publish-sync-done')
            # Release may flip after the loop's flush. Once this callback has
            # a backlog, its later events must go through the same FIFO.
            if self.mode in ('retire', 'cancel-before-commit') and (self.held or not self.release.is_set()):
                self.held.append(message)
                return b''
        return message
