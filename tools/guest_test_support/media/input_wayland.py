# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Test-only virtual Wayland seat for a private Sway compositor."""

import array
import ctypes as ffi
import os
import socket
import struct
import time


def wire(*args):
    return struct.pack(f'={len(args)}I', *(value & 0xffffffff for value in args))


class VirtualSeat:
    """Use the compositor's real input dispatch, not page event injection."""

    def __init__(self, path):
        self.conn = socket.socket(socket.AF_UNIX)
        self.conn.settimeout(5)
        self.conn.connect(str(path))
        self.reader = self.conn.makefile('rb')
        self.next_id = 2
        self.globals = {}
        self.send(1, 1, wire(2))  # wl_display.get_registry
        self.sync()
        self.bind('zwlr_virtual_pointer_manager_v1', 4)
        self.send(4, 0, wire(0, 5))
        self.bind('zwp_virtual_keyboard_manager_v1', 6)
        self.bind('wl_seat', 7)
        self.send(6, 0, wire(7, 8))
        self.next_id = 8
        self.sync()

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.reader.close()
        self.conn.close()

    def send(self, object_id, opcode, data=b'', fd=None):
        packet = wire(object_id, ((8 + len(data)) << 16) | opcode) + data
        if fd is None:
            self.conn.sendall(packet)
        else:
            assert self.conn.sendmsg([packet], [(socket.SOL_SOCKET, socket.SCM_RIGHTS,
                                                 array.array('i', [fd]))]) == len(packet)

    def bind(self, interface, object_id):
        name = self.globals[interface]
        text = interface.encode() + b'\0'
        self.send(2, 0, wire(name, len(text)) + text + b'\0' * (-len(text) % 4)
                  + wire(1, object_id))

    def sync(self):
        self.next_id += 1
        self.send(1, 0, wire(self.next_id))
        while True:
            object_id, header = struct.unpack('=II', self.reader.read(8))
            data = self.reader.read((header >> 16) - 8)
            opcode = header & 0xffff
            if object_id == self.next_id:
                return
            if object_id == 1 and opcode == 0:
                raise RuntimeError(data)
            if object_id == 2 and opcode == 0:
                name, size = struct.unpack_from('=II', data)
                self.globals[data[8:8 + size - 1].decode()] = name

    @staticmethod
    def now():
        return time.monotonic_ns() // 1_000_000

    def pointer_frame(self):
        self.send(5, 4)  # frame
        self.sync()
        time.sleep(.14)

    def point(self, x, y):
        self.send(5, 1, wire(self.now(), int(x * 100), int(y * 100), 96000, 54000))
        self.pointer_frame()

    def button(self, *states):
        for state in states:
            self.send(5, 2, wire(self.now(), 272, state))
            self.send(5, 4)  # frame
        self.sync()
        time.sleep(.14)

    def axis(self, source, amount=None, detents=None):
        self.send(5, 5, wire(source))
        if amount is None:
            self.send(5, 6, wire(self.now(), 0))  # axis_stop, vertical
        elif detents is not None:
            self.send(5, 7, wire(self.now(), 0, int(256 * amount), detents))
        else:
            self.send(5, 3, wire(self.now(), 0, int(256 * amount)))
        self.pointer_frame()

    def keyboard(self, layout):
        class Rules(ffi.Structure):
            _fields_ = [(name, ffi.c_char_p) for name in
                        ['rules', 'model', 'layout', 'variant', 'options']]

        lib = ffi.CDLL('libxkbcommon.so.0')

        def fn(name, result, *args):
            function = getattr(lib, name)
            function.restype = result
            function.argtypes = args
            return function

        ptr = ffi.c_void_p
        context = fn('xkb_context_new', ptr, ffi.c_int)(0)
        assert context
        try:
            names = Rules(None, None, layout.encode(), None, None)
            km = fn('xkb_keymap_new_from_names', ptr, ptr, ffi.POINTER(Rules), ffi.c_int)(
                context, ffi.byref(names), 0)
            assert km, layout
            try:
                self.ctrl = 1 << fn('xkb_keymap_mod_get_index', ffi.c_uint, ptr,
                                    ffi.c_char_p)(km, b'Control')
                text = fn('xkb_keymap_get_as_string', ptr, ptr, ffi.c_int)(km, 1)
                assert text
                try:
                    data = ffi.string_at(text) + b'\0'
                finally:
                    free = ffi.CDLL(None).free
                    free.argtypes = [ptr]
                    free.restype = None
                    free(text)
            finally:
                fn('xkb_keymap_unref', None, ptr)(km)
        finally:
            fn('xkb_context_unref', None, ptr)(context)
        fd = os.memfd_create('alloy-test-keymap')
        try:
            assert os.write(fd, data) == len(data)
            self.send(8, 0, wire(1, len(data)), fd=fd)
            self.sync()
        finally:
            os.close(fd)

    def key(self, code, state):
        self.send(8, 1, wire(self.now(), code, state))
        self.sync()
        time.sleep(.08)

    def mask(self, mask):
        self.send(8, 2, wire(mask, 0, 0, 0))
        self.sync()
        time.sleep(.08)

    def chord(self, code):
        self.key(29, 1)
        self.mask(self.ctrl)
        self.key(code, 1)
        self.key(code, 0)
        self.key(29, 0)
        self.mask(0)
