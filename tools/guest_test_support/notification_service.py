# SPDX-FileCopyrightText: 2026 Alex Indigo
# SPDX-License-Identifier: LGPL-3.0-or-later
"""A desktop notification service for tests: reports each notification as a JSON line
on stdout, and clicks or dismisses one when told to on stdin."""
import json
import sys
import threading

from gi.repository import Gio, GLib

NAME = 'org.freedesktop.Notifications'
PATH = '/org/freedesktop/Notifications'
INTERFACE = Gio.DBusNodeInfo.new_for_xml("""<node><interface name="org.freedesktop.Notifications">
<method name="GetCapabilities"><arg type="as" direction="out"/></method>
<method name="GetServerInformation"><arg type="s" direction="out"/><arg type="s" direction="out"/>
  <arg type="s" direction="out"/><arg type="s" direction="out"/></method>
<method name="Notify"><arg type="s" direction="in"/><arg type="u" direction="in"/>
  <arg type="s" direction="in"/><arg type="s" direction="in"/><arg type="s" direction="in"/>
  <arg type="as" direction="in"/><arg type="a{sv}" direction="in"/><arg type="i" direction="in"/>
  <arg type="u" direction="out"/></method>
<method name="CloseNotification"><arg type="u" direction="in"/></method>
<signal name="NotificationClosed"><arg type="u"/><arg type="u"/></signal>
<signal name="ActionInvoked"><arg type="u"/><arg type="s"/></signal>
</interface></node>""").interfaces[0]
DISMISSED, CLOSED_BY_CALL = 2, 3


def report(event, number=0, **details):
    print(json.dumps(dict(details, event=event, number=number)), flush=True)


class Service:
    def __init__(self, connection):
        self.connection = connection
        self.last = 0

    def signal(self, name, signature, *values):
        self.connection.emit_signal(None, PATH, NAME, name, GLib.Variant(signature, values))

    def call(self, _connection, _sender, _path, _interface, method, parameters, invocation):
        if method == 'GetCapabilities':
            result = GLib.Variant('(as)', (['actions', 'body', 'body-images', 'body-markup', 'persistence'],))
        elif method == 'GetServerInformation':
            result = GLib.Variant('(ssss)', ('probe', 'alloy', '1', '1.2'))
        elif method == 'Notify':
            _app, replaced, icon, title, body, actions, hints, _timeout = parameters.unpack()
            self.last = self.last if replaced else self.last + 1
            number = replaced or self.last
            result = GLib.Variant('(u)', (number,))
            report('shown', number, title=title, body=body, actions=actions[::2],
                   pictures=[icon, *(hints.get(key) for key in ('image-path', 'image-data'))])
        else:
            result = None
            number = parameters.unpack()[0]
            report('closed', number)
            self.signal('NotificationClosed', '(uu)', number, CLOSED_BY_CALL)
        invocation.return_value(result)

    def command(self, line):
        verb, number, *action = line.split()
        if verb == 'click':
            self.signal('ActionInvoked', '(us)', int(number), *(action or ['default']))
        else:
            self.signal('NotificationClosed', '(uu)', int(number), DISMISSED)


def read_commands(service):
    for line in sys.stdin:
        GLib.idle_add(service.command, line)


def acquired(connection, _name):
    service = Service(connection)
    connection.register_object(PATH, INTERFACE, service.call, None, None)
    threading.Thread(target=read_commands, args=(service,), daemon=True).start()


def main():
    Gio.bus_own_name(Gio.BusType.SESSION, NAME, Gio.BusNameOwnerFlags.NONE, acquired,
                     lambda *_: report('ready'), lambda *_: sys.exit('the name is taken'))
    GLib.MainLoop().run()


if __name__ == '__main__':
    main()
