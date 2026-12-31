#!/usr/bin/python3
# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""Owned private-bus logind/screensaver double. Never suspends or locks a host."""
import os

import dbus
import dbus.mainloop.glib
import dbus.service
from gi.repository import GLib

dbus.mainloop.glib.DBusGMainLoop(set_as_default=True)
bus = dbus.SessionBus()
names = [dbus.service.BusName(name, bus) for name in (
    'org.freedesktop.login1', 'org.freedesktop.ScreenSaver', 'org.alloy.AutoLockFixture')]
SESSION = 'org.freedesktop.login1.Session'
MANAGER = 'org.freedesktop.login1.Manager'
USER = 'org.freedesktop.login1.User'
OWN = '/org/freedesktop/login1/session/own'
ACCOUNT = '/org/freedesktop/login1/user/self'
# As for every program that a desktop starts in a unit of its own.
OUTSIDE = 'ALLOY_AUTOLOCK_OUTSIDE' in os.environ


class NoSession(dbus.DBusException):
    _dbus_error_name = 'org.freedesktop.login1.NoSessionForPID'


class Manager(dbus.service.Object):
    @dbus.service.method(MANAGER, in_signature='u', out_signature='o')
    def GetSessionByPID(self, pid):
        print('SESSION_BY_PID', int(pid), flush=True)
        if OUTSIDE:
            raise NoSession(f'PID {int(pid)} does not belong to any known session')
        return dbus.ObjectPath(OWN)

    @dbus.service.method(MANAGER, in_signature='u', out_signature='o')
    def GetUser(self, uid):
        print('USER', int(uid), flush=True)
        return dbus.ObjectPath(ACCOUNT)

    @dbus.service.method('org.freedesktop.DBus.Properties', in_signature='ss', out_signature='v')
    def Get(self, interface, property):
        assert interface == MANAGER and property == 'PreparingForSleep'
        return dbus.Boolean(False)

    @dbus.service.signal(MANAGER, signature='b')
    def PrepareForSleep(self, preparing):
        pass


class Account(dbus.service.Object):
    @dbus.service.method('org.freedesktop.DBus.Properties', in_signature='ss', out_signature='v')
    def Get(self, interface, property):
        assert interface == USER and property == 'Display'
        return dbus.Struct(('own', dbus.ObjectPath(OWN)), signature='so')


class Session(dbus.service.Object):
    @dbus.service.method('org.freedesktop.DBus.Properties', in_signature='s', out_signature='a{sv}')
    def GetAll(self, interface):
        assert interface == SESSION
        return {'Active': dbus.Boolean(True), 'LockedHint': dbus.Boolean(False), 'Class': 'user',
                'Seat': dbus.Struct(('seat0', dbus.ObjectPath('/org/freedesktop/login1/seat/seat0')), signature='so'),
                'User': dbus.Struct((dbus.UInt32(os.geteuid()), dbus.ObjectPath(ACCOUNT)), signature='uo')}

    @dbus.service.signal('org.freedesktop.DBus.Properties', signature='sa{sv}as')
    def PropertiesChanged(self, interface, changed, invalidated):
        pass

    @dbus.service.signal(SESSION, signature='')
    def Lock(self):
        pass


class Screen(dbus.service.Object):
    @dbus.service.method('org.freedesktop.ScreenSaver', in_signature='', out_signature='b')
    def GetActive(self):
        return False

    @dbus.service.method('org.freedesktop.ScreenSaver', in_signature='ss', out_signature='u')
    def Inhibit(self, app, reason):
        print('INHIBIT', app, reason, flush=True)
        return dbus.UInt32(7)

    @dbus.service.method('org.freedesktop.ScreenSaver', in_signature='u', out_signature='')
    def UnInhibit(self, cookie):
        print('UNINHIBIT', int(cookie), flush=True)

    @dbus.service.signal('org.freedesktop.ScreenSaver', signature='b')
    def ActiveChanged(self, active):
        pass


manager = Manager(bus, '/org/freedesktop/login1')
account = Account(bus, ACCOUNT)
session = Session(bus, OWN)
screen = Screen(bus, '/org/freedesktop/ScreenSaver')


class Control(dbus.service.Object):
    @dbus.service.method('org.alloy.AutoLockFixture', in_signature='s', out_signature='')
    def Trigger(self, trigger):
        print('TRIGGER', trigger, flush=True)
        if trigger == 'sleep':
            manager.PrepareForSleep(True)
        elif trigger == 'screen':
            screen.ActiveChanged(True)
        elif trigger == 'switch':
            session.PropertiesChanged(SESSION, {'Active': dbus.Boolean(False)}, [])
        elif trigger == 'logind-lock':
            session.Lock()
        else:
            raise ValueError(trigger)


control = Control(bus, '/org/alloy/Test')
print('READY_AUTOLOCK_BUS', flush=True)
GLib.MainLoop().run()
